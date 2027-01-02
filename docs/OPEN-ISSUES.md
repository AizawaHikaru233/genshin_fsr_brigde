# 未解决问题与待办

> 本文件是仓库内**唯一**的待办载体（见 `AGENTS.md` §一.7）。
> 只记**尚未解决**的事项，每条按「现状 / 影响 / 推进需要什么 / 相关代码位置」写全，读者不看别处也能接手。
> **改动历史不在这里**：某段代码为什么是现在这样，用 `git log` / `git blame` 查。
> 条目关闭后直接删除；要留结论就移入文末「已解决」，并注明解决它的提交。
> **章节号一经分配不再复用** —— 条目删除后编号留空（例如 13 之后直接是 16），因为代码注释按编号引用，重编号会让旧注释指向错误条目。

最后更新：2027-01-02

> 本文用 E0–E3 标注证据强度：E0 静态阅读 / E1 离线可复现实验 / E2 实机运行日志 / E3 玩家侧反馈。

---

## 13. `FfxZeroCopy` / `FfxZeroCopyOutput`（输入/输出零拷贝，实验键）只在 NVIDIA / AMD + native 同步路径生效

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段提供 `FfxZeroCopy`（输入颜色零拷贝，默认 `0`）与 `FfxZeroCopyOutput`（输出 RT 零拷贝，默认 `0`，依赖 `FfxZeroCopy=1`）。开启且 `FbBackend=native`、`FfxAsyncUpscale=0` 时，桥在 `ID3D11Device::CreateTexture2D` 里给候选颜色/输出纹理加 `D3D11_RESOURCE_MISC_SHARED | SHARED_NTHANDLE`（不改 BindFlags），D3D12 侧直接打开共享纹理供 FFX 读输入 / 写输出，跳过每帧对应的 `CopyResource`；深度/运动、NGX 后端、异步模式一律走原路径。输入侧预算为进程生命期最多 16 张 / 256 MiB（张数上限 2026-11-28 由 8 抬到 16，依据见下「已知缺陷」段的 E2 观测）。

**厂商门禁（2026-11-28 建立；2026-12-04 扩展至 AMD）**：该键**只在 NVIDIA（`0x10DE`）与 AMD（`0x1002`）上生效**。桥在**首次**纹理创建时按「首个成功路由的适配器厂商」判一次（每进程一次，结论粘滞），其余厂商（含 Intel 与厂商未识别=0）时：不注入共享标志、不下调候选/预算，并同时关掉后端的输入/输出零拷贝请求位 ⇒ 渲染与后端口径都与键=0 相同；日志只留一条 `zc_vendor_gate vendor=0x…. supported=0|1 need=0x10DE|0x1002 action=allow|deny zc_req=on|off out_req=on|off backend=native|ngx async=0|1 inject=on|off inject_out=on|off reason=…`。

> 注意：非放行厂商 + 键=1 时日志里仍会看到 `vtable_clone_result what=device … patches=3`（键=0 为 2）并多出 `device_extended` 的补丁与 5 条 `texture_device_interface_hook` DEBUG —— 纹理钩子照装、门禁在钩子内部把关，**这是预期差异**，不是门禁失效。

**已实测（2026-11-28 RTX 4070 SUPER + 2026-12-04 RX 9070 XT）**：

- **AMD（2026-12-04，AMD Radeon RX 9070 XT，`0x1002` / `0x7550`）**：
  - **E1 离线探针**：输入 `1920×1080` `fmt23` `bind=0x28` `misc=0x802` → D3D12 `OpenSharedHandle` + typed SRV 读 `d11_srv=1 open=1 d12_flags=0x21 diff_bytes=0`（8,294,400 B 全字节一致）；输出 `3840×2160` `fmt23` `bind=0xA8` `misc=0x802` → D3D12 typed UAV 写 → D3D11 读回 `open=1 allow_uav=1 d12_flags=0x25 diff_bytes=0`（33,177,600 B 全字节一致）；同卡 GPU 时间戳测得两路 `CopyResource` 中位数 `8.64 + 25.52 = 34.16 µs/帧`。
  - **E2 实机**（发布构建 + `FfxAsyncUpscale=0` + `FfxZeroCopy=1` + `FfxZeroCopyOutput=1` + `upscale=debug`，约 1.5 分钟 / `19,456` 帧，覆盖 3 个实例、多次场景切换及游戏内渲染精度 `0.5 → 0.2 → 0.5` 切换）：
    - `zc_vendor_gate vendor=0x1002 supported=1 need=0x10DE|0x1002 action=allow zc_req=on out_req=on backend=native async=0 inject=on inject_out=on reason=ok`；
    - 输出零拷贝：27/27（100%）采样行 `zc_out=1 zc_out_reason=ok`，`zc_out_fallback=0`；
    - 输入零拷贝：24/24（100%）`1920×1080` 采样行 `zc_in=1 zc_reason=ok`（首帧 `zc_in_cache=0`，后续 23/23 `zc_in_cache=1`；`zc_mark_of_input` 2→5→6→10→13）；切至 `0.2`（`768×432`，低于 `1280×720` 候选下限）时 3/3 正常回退 `zc_in=0 zc_reason=not_shared` 且 `zc_out=1` 仍生效，切回 `0.5`（`recreates=2`）后立刻恢复 `zc_in=1 zc_in_cache=1 zc_mark_of_input=13`；
    - 全程 0 `[ERROR]`，用户确认画面全程正常、无黑屏/花屏/闪烁；本局 `zc_mark` 累计至 `14 / 16`（未触发耗尽，但也印证频繁切场景/精度会推进静态预算）。
- **NVIDIA（2026-11-28，RTX 4070 SUPER）**：

- Stage 1（门禁前，3840x2160 全屏）：正向 `zc_mark` 命中 6 张、全部采样派发行 `zc_in=1`（首帧 `zc_in_cache=0`，之后 `=1`）；键 `0` 时纹理创建钩子根本不安装、行为与改动前一致；`async=1` 与 `FbBackend=ngx` 两个负例均 `zc_in=0` 并回退原拷贝。四轮均无错误日志、画面正常。
- 厂商门禁（2026-11-28，native + 同步 + `upscale=debug`，该轮构建；**旧格式** —— 当前构建的这一行已追加 `backend=`/`async=`/`inject=`/`reason=`）：NVIDIA 正向 `zc_vendor_gate vendor=0x10DE supported=1 need=0x10DE action=allow zc_req=on`（每进程 1 条）、`patches=3`、`zc_mark=8`、19/19 条 `zc_in=1 zc_reason=ok`（首帧 `zc_in_cache=0`）、153 FPS、画面正常；同构建键 `0` 对照：0 条 `zc_vendor_gate`、`patches=2`、`zc_mark=0`、35/35 条 `zc_in=0 zc_reason=off`、0 错误。
- 门禁的「非 NVIDIA」分支：把厂商常量临时改成 `0x1002` 的一次性试验构建（不入库）在 NVIDIA 机器上跑出 `zc_vendor_gate vendor=0x10DE supported=0 need=0x1002 action=deny zc_req=off`、`patches=3`、`zc_mark=0`、`zc_budget_exhausted=0`、18/18 条 `zc_in=0 zc_reason=off`、0 错误、画面正常 ⇒ 该分支的**行为**已实机证明；但「真实 AMD 驱动上建共享纹理/共享句柄会不会失败」仍未验证（本机无 A 卡）。

**已知缺陷：候选判据过标，8 张预算可能被非输入纹理吃满（2026-11-28 第 5 轮实机）**

第 5 轮（native + 同步）在**启动后 53 秒内**（DLL 初始化 11:23:19 → 11:24:13 记满第 8 张）就标满 8 张：`zc_mark index=1/2/3` 在 11:23:35、`4/5/6` 在 11:23:58、`7/8` 在 11:24:12，紧接着

```
zc_budget_exhausted marked=8 reserved=8 reserved_bytes=66355200 skipped=1 limit_textures=8 limit_bytes=268435456
（旧格式；当前构建的同一行字段为 marked_total= / reserved_now= / reserved_bytes_now= / skipped_total= / limit=）
```

⇒ 第 9 张候选没有注入。候选判据（format 23 + `RT|SRV` + 1 mip/array/sample + 两维 ≥1280×720 + 宽 < 后缓冲）确实会命中多张同规格的 1920×1080 渲染目标，其中只有一部分是 FSR 颜色输入。

**影响**：~~零拷贝是否生效取决于真实输入纹理是否排在预算耗尽之前，长会话 / 多次场景重建后可能静默退化为全拷贝~~（**2026-11-28 13:36 实测证伪**，见下）。实际影响仅为非输入纹理白占共享资源与 VRAM（3–8 张 × 7.91 MiB ≈ 24–63 MiB），正确性不受影响（未注入的纹理在 dispatch 侧校验失败后走原拷贝；该轮仍 `zc_in=1`、`reason=ok`）。

**2026-11-28 13:36 观测落地（E2，native + 同步 + 键=1，`upscale=debug`）**：已加四项观测——`zc_mark` 行 `ptr=`、一次性 `zc_first_hit mark_of_input=<第几号 mark> marked_total= reserved_now= reserved_bytes_now= limit_textures= limit_bytes=`、采样行 `zc_mark_of_input=`、`zc_budget_exhausted … limit=<textures|bytes|textures+bytes>`。实测（同一构建两轮）：第一轮 `zc_first_hit mark_of_input=2`、采样行 `zc_mark_of_input=2` × 25/25（`zc_in=1` 25/25、0 error）；第二轮出现**两批各 3 张**（`zc_mark` 1/2/3 与 4/5/6），`zc_mark_of_input` 先 **2**（×11）后 **5**（×10），`zc_in=1` 21/21 ⇒ **真实输入 = 每批 3 张里的第 2 张，序号随场景加载推进（2、5、8、11…）**。

⇒ 8 张上限只覆盖前两批：第 3 批输入 = 8 仍在限内，**第 4 批输入 = 11 超出 ⇒ 静默退化为全拷贝**。原「长会话可能静默退化」的推断由此获得实测链条（`zc_mark_of_input` 2→5）。

**处置（已实施）**：① **抬上限**：`k_zc_max_textures` 8 → **16**（字节上限保持 256 MiB：1080p 每张 8.29 MB ⇒ 16 张 132.7 MB 由张数先触顶；1440p 渲染 14.06 MB/张时 256 MiB 允许 18 张）。② **不收紧候选**（`BindFlags` 精确相等会冒漏真实输入的风险，后端本就不读 `BindFlags`）；③ 记录真实输入是第几号 mark，`zc_budget_exhausted` 带 `limit=` 四态；④ **弱引用生命周期自动回收（2026-12-04 已实施）**：注入成功后通过 `ID3D11Texture2D::SetPrivateDataInterface` 挂载无锁 `ZcBudgetToken`（不增加纹理强引用；挂接失败时 `disarm()` 安全退回静态占额），当游戏与后端 `release_zc_inputs()` 释放旧纹理、D3D11 销毁纹理对象时自动归还 `g_zc_reserved` / `g_zc_reserved_bytes` 并递增 `g_zc_reclaimed`，使 16 张 / 256 MiB 从「进程静态配额」变为**活跃在位预算**；同时 `zc_register_mark` 改为 32 槽环形覆写，`zc_mark` 改用单调 `g_zc_marked` 保持前 16 条 INFO / 后续 DEBUG 计数闸门。
  - **E1 实证（RX 9070 XT，D3D11+D3D12）**：连续 30 批 × 3 张 = 90 张 1080p `0x802` 共享纹理 + 30 次 D3D12 `OpenSharedHandle` 全部成功，释放后 `reserved=0 bytes=0 reclaimed=90`；同时存活 16 张时第 17 张仍被拦截，释放 1 张后立刻放行。
  - **E2 实机（2026-12-04，RX 9070 XT，`FfxAsyncUpscale=0` + `FfxComputeQueue=1` + `FfxZeroCopy=1` + `FfxZeroCopyOutput=1` + `upscale=debug`）**：经历登录→大世界与 `0.5 → 0.3 → 0.2 → 0.5` 精度切换，观测到活跃预算实时回收且恒等式 `zc_live + zc_reclaimed == zc_mark` 全程成立（`3+0=3` → 切场景 `5+1=6` → 切低精度 `2+4=6` 释放 3 张 → 切回 `0.5` 后 `5+4=9`）；25/25 条 1080p 采样行 `zc_in=1 zc_reason=ok`、30/30 条 `zc_out=1 zc_out_reason=ok`、0 条 `zc_budget_exhausted`、0 `[ERROR]`、画面无异常。

> 原可选修法（备查，已不采用）：① 收紧候选（`BindFlags` 精确等于 `RT|SRV`、排除已知中间 RT）；② dispatch 首次命中时记录“真实输入是第几号 mark”，据此判断 8 张够不够；③ 保留现判据，但把 `zc_budget_exhausted` 提升为可见告警，并在低频行里区分「候选已满」与「非候选」。

**未验证**：

- Intel（`0x8086`）与未识别厂商（`vendor=0`）：仍由厂商门禁 fail-closed 回退（键=1 等同键=0）；AMD RDNA2/RDNA3 等其它代际尚未逐代实测（已实测 RDNA4 / RX 9070 XT）。
- AMD 10 分钟以上长会话稳定性（当前 RX 9070 XT E2 覆盖 19,456 帧 / 3 实例 / 2 次精度重建，但时长约 1.5 分钟）。
- 交换链 `ResizeBuffers` / 窗口模式切换导致的输出尺寸变化路径仍未验证（游戏内渲染精度缩放触发的 `ensure_pool` 重建 `recreates=0→1→2` 已在 2026-12-04 RX 9070 XT E2 实测恢复正常）。
- 并发存活超过 16 张触发预算上限后的实机回退行为本身（E1 探针已验证第 17 张并发存活被拒并在回收后放行；实机因为活跃预算自动回收，常驻仅 2–5 张未触顶）。
- 性能收益：未做 PresentMon A/B，**不得**对外声称改善帧率。

**推进需要什么**：

1. **AMD 长跑与 RDNA2 实测**：在 RDNA2（默认同步模式）或 RDNA4 上以 `FfxZeroCopy=1`、`FfxZeroCopyOutput=1`、`FfxAsyncUpscale=0` 跑 10 分钟以上长会话，确认无画面异常与内存/句柄问题；若需放行 Intel（`0x8086`），须先完成 E1 探针 + E2 实机。
   - 失败/回退记录：2026-11-28 12:09 首次以门禁构建进入世界时游戏在 `ReShade64.dll`（RenoDX）崩溃一次（0xC0000005 @0x1311ce，Windows 事件日志 Application Error 12:09:30），随后同构建重跑 3 次均正常（正向 20 条 dispatch / 键=0 17 条 / 0x1002 与最终回归见下），判定为 ReShade/RenoDX 侧偶发、与门禁无因果证据；如再复现需按同样方式记录。
2. **性能**：用 `DX11FSRBRIDGE_DIAGNOSTICS=OFF` 发布构建（且关闭 `upscale=debug`）+ PresentMon 做键 `0`/`1` 三段 A/B，改善 <1% 就按规范写“未测出收益”。注意 PresentMon 需要管理员权限（非提权运行会以 `failed to start trace session: access denied` 退出）。
3. **默认开启决策**：活跃预算回收已落地，但跨厂商/长跑与 PresentMon A/B 仍待补齐；若后续决定默认开启，需同时将两键加进 `scripts/Deploy-Bridge.ps1` 的 `$configValues`（当前有意不加：该脚本每次部署都会覆盖 ini，会抹掉用户手改的 opt-in）。

**已修复（2026-11-28）：注入判据现在也看「后端会不会真的用它」**

原先的缺口：键=1 且 `FbBackend=ngx` 或 `FfxAsyncUpscale=1` 时，桥仍会给候选纹理加 `0x802`，而后端永远不会用上它（`zero_copy_enabled()` 要求 native + 同步）⇒ 白占 VRAM 与共享句柄。

现在的做法：厂商门禁同一处再判一次「后端可注入」（`FfxBackend.h` 的 `zero_copy_injectable()`，只读启动期常量、**不取锁**，也不要求 D3D12 设备/队列就绪 —— 纹理创建远早于后端 init，要求就绪会恒 false），注入条件 = **厂商放行 && 后端可注入**（native 且 `FfxAsyncUpscale=0`）；只要综合结论是「不注入」，就同时 `set_zero_copy(false)` 关掉后端请求位，桥与后端口径一致。日志行扩展为：

```
zc_vendor_gate vendor=0x…. supported=0|1 need=0x10DE action=allow|deny zc_req=on|off \
               backend=native|ngx async=0|1 inject=on|off reason=ok|vendor|backend|async|multiple
```

读法：

- `action=` 只表示**厂商门禁**；`inject=` 是「门禁这一层会不会注入」的综合结论 ——**放行 ≠ 一定注入**：放行之后还要过尺寸/格式候选与预算闸门，那两步不进这一行；`reason=` 给不注入的**第一个**原因（优先级 vendor > backend > async，两个条件同时不满足时打 `multiple`）。
- `zc_req=` 是**门禁判定之前**的请求位快照（= ini 的 `FfxZeroCopy`）。门禁关闭后会调 `set_zero_copy(false)`，若在关之后再读就永远打 `off`、看不出用户其实开了键；要看「现在真的生效吗」请看 `inject=` 与后续 `ffx12_dispatch` 的 `zc_in=` / `zc_reason=`。
- `FfxAsyncUpscale` **默认为 1**（部署脚本只给 RDNA2 写 0）⇒ NVIDIA + 键=1 + 默认配置下会打出 `inject=off reason=async`，**这是设计行为**：要实测零拷贝必须显式设 `FfxAsyncUpscale=0`。`FbBackend=ngx` 同理（`reason=backend`）。
- 并发边界：门禁在**首个**键=1 的纹理创建时才判定（此时后端类型/异步模式已定，但同刻可能有别的线程也在建纹理）。判据是**在注入闸门处重新读一次结论**：读到「放行」才注入；读到「未判定」⇒ 按 fail-closed 跳过，并留一行 `zc_gate_loser_skip count=1 note=skipped-before-gate-decided`（每进程最多一行）；读到「拒绝」⇒ 静默跳过（每张纹理都如此，不记录）。该标记与「本次读到未判定、且因此没有注入」严格同源（结论已发布但本次读尚未可见也算此列）。`count=1` 只证明「出现过一次输家」，是字面标记**不是累计计数**（没有累加器，其它输家不再单独记录）。该判定点与候选/预算判定互斥（未定案时根本不进那段，小纹理也会被计入），所以「出现过输家」不代表漏掉一张颜色输入。
- **实测（2026-11-28 实机，RTX 4070 SUPER，同一构建四轮）**：native + 同步 + 键=1 ⇒ `action=allow zc_req=on backend=native async=0 inject=on reason=ok`、`zc_mark` 6 张、`zc_in=1` 17/17；ngx + 同步 + 键=1 ⇒ `backend=ngx async=0 inject=off reason=backend`、`zc_mark` **0 张**、`zc_in=0 zc_reason=off` 22/22；native + 异步 + 键=1 ⇒ `async=1 inject=off reason=async`、`zc_mark` **0 张**、`zc_in=0 reason=off` 20/20；键=0 ⇒ 门禁行 **0 条**、`patches=2`、`zc_mark` 0 张、`zc_in=0` 22/22。四轮均无本插件 ERROR（ngx 轮另有 25 条 `[ERROR] [upscale] ngx_*`，是该后端既有的日志口径 `log_ngx_error`，与本改动无关）。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `Config::ffx12_zero_copy`、`need_create_texture_hook()`、`zc_input_candidate()`、`hooked_create_texture_2d()`、注入门禁的 `k_zc_vendor_nvidia`/`g_adapter_vendor`/`g_zc_gate_state`（三态常量 `k_zc_gate_undecided`/`k_zc_gate_allow`/`k_zc_gate_deny`）/`g_zc_gate_loser_seen`/`zc_vendor_gate`/`zc_gate_loser_skip` 与 `record_adapter_info()`；`Dx11FsrBridge/FfxBackend.h` 的 `zero_copy_injectable()`/`zero_copy_requested()`；`Dx11FsrBridge/FfxBackend.cpp` 的 `ZcInput`、`set_zero_copy()`、`zero_copy_enabled()`、dispatch 决策块、`release_zc_inputs()`；`Dx11FsrBridge/Dx11FsrBridge.package.ini` 的 `FfxZeroCopy`。

### 厂商门禁的扩展步骤（面向后续接手者，2026-11-28 补；2026-12-04 更新）

门禁**只有一处判据**：纹理创建钩子里的 `vendor_allowed = (gate_vendor == k_zc_vendor_nvidia || gate_vendor == k_zc_vendor_amd)`；结论写入粘滞三态 `g_zc_gate_state`（`undecided` / `allow` / `deny`），一次判定、本进程不再重判。要继续放行其它厂商（如 Intel `0x8086`），**只改那一处谓词并同步 `need=` 允许集合格式串**，不需要动其它任何地方。

**必须遵守的边界**（改动下面任一处都会让门禁失效或误伤别的键）：

1. 不要把这个条件塞进 `need_create_texture_hook()`：钩子安装早于适配器路由（此刻厂商未知 ⇒ 条件恒假 ⇒ 钩子永不安装），且该谓词还被纹理创建追踪与 LDR 终态两个诊断键共用。
2. 不要改判定时机：必须在厂商已落值、纹理创建时判定；`g_adapter_vendor == 0`（未知）时 fail-closed 是刻意行为，不是缺陷。
3. 不要改 `zero_copy_injectable()`：它判的是「后端类型 + 异步交叠」，与厂商正交。
4. 不要为放行而放宽 `zc_input_candidate()` / `zc_output_candidate()` 的尺寸/格式判据与张数/字节预算：那些决定「哪些纹理值得共享」，不是「本厂商能否共享」。

**放行后仍然可能不生效**：注入还要求 `FbBackend=native` 且 `FfxAsyncUpscale=0`，否则日志给出 `reason=backend` / `reason=async`、`inject=off`。

**改代码之前必须先拿到目标厂商的证据链**（顺序不可颠倒）：

1. **E1 探针**：确认该驱动下「D3D11 创建时注入 `0x802` 的纹理」能被 D3D12 打开并按 typed SRV 正确读取（NVIDIA 上的实测口径：打开后 flags 含 `ALLOW_UNORDERED_ACCESS`、typed SRV 逐字节比对 `diff_bytes=0`）。失败形态是**黑屏/花屏而不是报错**，所以这一步不能只看返回值。
2. **E2 实机**：用放行后的构建按本节的观测口径跑（输入侧 `zc_mark` / `zc_first_hit` / 采样派发行的 `zc_in=1`；输出侧 `zc_out_mark` 与 `zc_out=1`），至少覆盖两次场景切换与 10 分钟以上连续运行。
3. **失败即回退**：若出现黑屏/花屏/崩溃，保留失败记录并把门禁改回单厂商（按仓库规范标注被证伪的结论，而不是删掉记录）。

**多厂商日志口径（2026-12-04 已落地）**：门禁日志行的 `need=` 已改为允许集合格式（当前 `need=0x10DE|0x1002`），后续再扩展厂商时同步追加至该集合即可。

**刻意不做的事**：目前**不**提供 ini 键或环境变量来关闭厂商门禁。理由：该路径的失败形态是黑屏，把开关暴露给用户等于把未验证组合的风险直接下放；实验者要验证，请改上面这一处谓词并自行构建（产物不随包分发）。
---

## 18. `FfxComputeQueue`（D3D12 异步计算队列，默认 `1`，RDNA2 与同步模式为 `0`）：RX 9070 XT 实测有效，跨厂商逐代实测仍待补充

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段提供 `FfxComputeQueue`（2026-12-19 起默认 `1`；RDNA2 及同步模式（`FfxAsyncUpscale=0`）为 `0`）。

- 键=`1`（默认）：在 `FfxBackend.cpp` 的 `init_locked()` 中以 `D3D12_COMMAND_LIST_TYPE_COMPUTE` 创建队列与 3 槽命令环（创建失败时自动回退 `DIRECT`）；仅当 `g_async_upscale` 为真时启用（同步模式下自动走 `DIRECT`）。启动横幅打印 `queue=compute`（回退时为 `queue=direct`）。`dispatch_gpu_shared` 内的资源屏障全部为 `COMMON <-> NON_PIXEL_SHADER_RESOURCE / UNORDERED_ACCESS`，与 `COMPUTE` 队列契约兼容。
- 键=`0`（RDNA2 / 同步模式 / 手动关闭）：使用 `D3D12_COMMAND_LIST_TYPE_DIRECT`；启动横幅打印 `queue=direct`。
- **部署与磁盘策略**：`scripts/Deploy-Bridge.ps1` 的 `$configValues` **有意不包含**本键（与 `FfxAsyncUpscale` 同理，由安装器按显卡写入：RDNA2→`0`、其余→`1`，避免部署覆盖用户手改）；缺键时代码内部缺省为 `1` 且同步模式自动退回 `DIRECT`。

**已实测（2026-12-04，AMD Radeon RX 9070 XT，`0x1002` / `0x7550`）**：

- **E1 离线探针**（实包 `amd_fidelityfx_upscaler_dx12.dll`）：
  - D3D12 Debug Layer 校验：`4.1.2` / `3.1.6` / `2.3.4` 三版本在 `COMPUTE` 队列上均 `init=1 rc=0`、`errors=0 warnings=0`；FSR 4.1.2 4K 输出与 `DIRECT` 逐像素完全一致（`diff_pixels=0`、`max_ch_diff=0`）。
  - 交叠基准（`/O2`，无 Debug Layer，A/B/B/A）：同步无交叠时 `COMPUTE` 略慢约 70–80 µs（GPU `1264.2 µs` vs `1186.1 µs`）⇒ **仅建议配合 `FfxAsyncUpscale=1` 使用**；异步模式下与 `0.733 ms` D3D11 4K alpha-blend ROP/UI 负载并行时，`DIRECT` 几乎串行（`2.010–2.026 ms`），`COMPUTE` 经硬件 ACE 并行降至 `1.874–1.884 ms`（`−0.136 ms/帧`，`−6.8%`）；与 100% 占满 CU/TMU 的重度像素着色器并行时两者持平（差 0.4–0.7%）。
- **E2 实机**（发布构建 + `FfxAsyncUpscale=1` + `FfxComputeQueue=1` + `level=INFO`）：启动横幅命中 `FFX : FSR4.1.2  [OK]  queue=compute`，连续运行 `17,408` 帧（2 个实例、登录→大世界切换）、`ffx_rc=0`、0 `[ERROR]`，用户确认画面全程正常、无异常。
- **E2 实机 A/B（2026-12-19，RX 9070 XT + OptiScaler v0.9.5 + `OptiScalerTimeBridge`，4K 0.5 HDR10 同点位，无诊断构建）**：`FfxComputeQueue=0` 为 `220 FPS / Upscaler Time 1.28 ms`；`=1`（保持 `FfxAsyncUpscale=1`）为 `226 FPS / 1.57 ms`（整帧 `-0.13 ms/帧`，约 +6 FPS；单项变长系 ACE 与 D3D11 渲染争抢资源所致，与离线 E1 `-0.136 ms/帧` 吻合）。

**未验证 / 待办**：

1. **跨厂商与多代 GPU 兼容性**：NVIDIA、Intel Arc 及 AMD RDNA2/RDNA3 尚未逐代实测 `COMPUTE` 队列上的 FFX 派发稳定性与驱动开销（RDNA2 已由安装器/启动器写入 `0` 并在同步模式下自动走 `DIRECT`）。
2. **与 OptiFG 共存**：尚未在加载 OptiFG 帧生成的组合下实测 `FfxComputeQueue=1`。

**相关代码位置**：`Dx11FsrBridge/FfxBackend.h`（`set_compute_queue` / `queue_type_name`）、`Dx11FsrBridge/FfxBackend.cpp`（`g_compute_queue`、`g_queue_type_name`、`init_locked` 队列与命令环创建、`shutdown` / `recover_device_removed_locked` 复位）、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`load_config` 读取点与 `log_focus_block` 横幅）、`Dx11FsrBridge/Dx11FsrBridge.package.ini`。

---

## 19. `NgxReflex` Phase 1 / Phase 2（NVIDIA Reflex 低延迟，默认 `on`）：Render 线程精准边界与诊断遥测已落地，其余分支与外部 A/B 未验证

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段提供 `NgxReflex`（默认 `on`；接受 `off`/`on`/`boost` 与数字 `0`/`1`/`2`，大小写无关）。仅在 `FbBackend=ngx` 且 NVIDIA 显卡时生效（`native` 后端不挂载）：`Sleep` 完成后立即发 `SIMULATION_START(0)`，本帧首个 D3D11 RT/DSV/UAV 绑定（`hooked_om_set_render_targets*`，已排除 `D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL` 与 `D3D11_KEEP_UNORDERED_ACCESS_VIEWS`）在 Present 线程发 `SIMULATION_END(1) + RENDERSUBMIT_START(2)`（`try_fb_upscale_draw` 兜底），`Present` 前（已过滤 `DXGI_PRESENT_TEST`）发 `RENDERSUBMIT_END(3) + PRESENT_START(4)`，`Present` 后发 `PRESENT_END(5)` 并调用 `NvAPI_D3D_Sleep`。仅诊断构建（`DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1`）每 256 次 `Sleep` 在锁外调用 E1 实证 `NvAPI_D3D_GetLatency`（`15400 B`、`0x00013C28`）输出 `ngx_reflex latency_stats`，生产构建零遥测代码与静态缓冲。设备绑定改为通用 `IUnknown`（支持显式 D3D12 设备与 D3D11/D3D12 自动探测）；`nvapi64.dll` 不可用时借用已加载 `fakenvapi.dll`（不卸载借用模块），`GetSleepStatus` 改为可选，激活日志补充 `provider=` 与 `dev=`。冲突判定改为仅在 Streamline（`sl.dlss_g.dll` / `sl.reflex.dll`）存在时输出一次 `ngx_reflex yield reason=...` 并退让（不再因 `OptiScaler.ini` 帧生成/限帧配置主动退让，以便 OptiScaler 转 FSR 等模型识别 Reflex）。`D3D12SwapChainProxy` 非 Streamline 路径在锁外接入 Reflex 帧前/帧后/Resize 回调（RAII 保证异常早退闭合帧且不持锁 Sleep）。任一设备/NVAPI 失败锁存 disabled 并尝试 `SetSleepMode(disable)`，游戏按原路径继续（fail-open）。`NgxReflex=off` 时不安装 Present 钩子、不加载 NVAPI。

**实机验收（Phase 1，2026-12-20，RTX 4070 SUPER，HDR10，发布构建，`NgxReflex=on`）**：用户目视确认「画面没问题」并正常退出。日志：`ngx_core backend=ngx`、`ngx_reflex armed mode=on set_sleep_rc=0 status_rc=0 low_lat=0 vrr=0 cpl_vsync=0`（仅 1 次，位于首个 Present 之前，故 `low_lat=0` 属预期时序）、`present frame=1→17408`、`DISPATCH_OK`×24（`gen=1→16384`）、`ngx_vt_guard armed wrappers=10`；0 `ngx_reflex yield` / 0 `ngx_reflex disabled` / 0 `DISPATCH_FAILED` / 0 `ngx_vt_guard trip|state` / 0 崩溃，`Call QuitApplication` → `OnApplicationQuit` 正常退出。

**实机验收（Phase 2 Render 线程精准边界 + 诊断遥测，2026-12-25，`1763b8b`，RTX 4070 SUPER，4K HDR10，`NgxDlssg=off` + `NgxReflex=on`）**：
- **诊断构建**：`ngx_reflex armed mode=on provider=nvapi64 dev=d3d11 set_sleep_rc=0 status_rc=0`，采集 `48/48` 条 `ngx_reflex latency_stats` 全部 `valid=64 pcl_n=64`，`present frame=12288`、`gen=10240 DISPATCH_OK`，0 错误/告警；常规 4K 3D 稳态 `sim_us ~91–158 µs`、`submit_us ~2.8–4.4 ms`、`present_us ~0.2 ms`、`gpu_active_us ~5.3–6.0 ms`、`osq_us - gpu_us ~16–58 µs`、`pcl_us ~6.6–8.0 ms`；较重 3D 段 `submit_us ~4.3–5.4 ms`、`gpu_active_us ~5.9–6.6 ms`、`osq_us - gpu_us ~0.25–2.0 ms`、`pcl_us ~7.3–9.4 ms`。
- **生产无诊断构建**：`ngx_reflex armed mode=on provider=nvapi64 dev=d3d11 set_sleep_rc=0 status_rc=0`、`latency_stats` 0 行、`present frame=13312`、`gen=8192 DISPATCH_OK`、`camera_calls=5121 native_faults=0`，0 错误，用户目视确认「画面没问题」（未做外部 PresentMon A/B，不宣称额外 FPS 或延迟改善百分比）。

**未验证 / 待办（NOT VERIFIED）**：

1. **其余 E2 分支待做**：原生 NVAPI 路径（不开 DLSS-G）的 `NgxReflex=off` 回归（0 新增日志 / 不安装 Present 钩子）、`NgxReflex=boost`、非法值分支（`pending_warnings` 回放 `ngx_reflex config_warn reason=mode_invalid raw=...` 并回落 `off`）及 OSD `On ↔ Boost` 热切（`5509a51` 已接入双路径运行期 `On ↔ Boost` 热切，其中 Streamline `sl.reflex` 路径已在 §20 通过 E2 实机验证，原生 NVAPI 路径仅 E1 构建与单测覆盖）；默认 `on` 经 `D3D12SwapChainProxy` 代理路径与 Streamline 冲突退让仍缺单独实机日志对照。改完 ini 后切换 `off` 仍需重启游戏。
2. **`GetSleepStatus` 的 `low_lat` 翻转未验证**：激活时在首个 `Present`/`Sleep` 之前查询一次，实测 `rc=0 low_lat=0`；首次 `Sleep` 后 `low_lat` 是否变为 1 尚无日志证据。
3. **无外部 A/B 数据**：尚未用 PresentMon 等外部工具做 `off`/`on`/`boost` 同场景对照；不声明延迟或帧率改善百分比（禁用进程内热路径计时探针）。
4. **冲突检测仅首次激活一次**：首次 Present 之后才延迟加载 Streamline、或中途在 OptiScaler 菜单开启 FG/限帧时不会二次检测；遇到此类情况需重启或手动 `NgxReflex=off`。
5. **主线程模拟边界未接入（暂不推进）**：Phase 2（`1763b8b`）已将 Render 线程边界修正至 `Sleep` 后发 `SIMULATION_START`、首 D3D11 RT/DSV/UAV 绑定发 `SIMULATION_END + RENDERSUBMIT_START`（覆盖完整 D3D11 提交 `2.8–5.4 ms`）；实测常规 4K 稳态 `osq_us - gpu_us` 已仅 `~16–58 µs`，暂不挂接高风险主线程 `PeekMessageW` / `PlayerLoop` 钩子。
6. **遥测与退出符号边界**：`NvAPI_D3D_GetLatency` 已在诊断构建（`DX11FSRBRIDGE_ENABLE_DIAGNOSTICS=1`）每 256 次 `Sleep` 采样（生产构建零开销/零静态缓冲）；`NvAPI_Unload` 仅做可选解析不调用，正常退出不调用 `SetSleepMode(disable)`（由 OS/驱动随进程回收）。

**推进需要什么**：按上述剩余分支各跑一局并核对日志；若需量化收益，需提权后用外部工具做无诊断构建 A/B。

**相关代码位置**：`Dx11FsrBridge/NgxReflex.h`、`Dx11FsrBridge/NgxReflex.cpp`、`Dx11FsrBridge/NgxReflexTest.cpp`、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`load_config`、`optiscaler_reflex_conflict_probe`、`swapchain_present_hook_needed`、`hooked_present`、`hooked_om_set_render_targets`、`hooked_om_set_render_targets_and_uavs`、`install_context_hooks`、`try_fb_upscale_draw`、`hooked_resize_buffers`、`install_swapchain_hooks`、`DllMain`）、`Dx11FsrBridge/Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`。

---

## 20. `NgxDlssg` Phase 1（NVIDIA DLSS-G 帧生成，opt-in 默认 `off`）：`Ngx12Backend` / Y 翻转 / Preset B / 状态跃迁单帧 `reset` / 真实相机矩阵 / 静态世界运动矢量去量化已落地，剩余评估待办

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段新增 `NgxDlssg`（默认 `off`；接受 `off`/`0`、`on`/`1`/`2x`、`3x`..`6x`、`dynamic`、`dynamic:<FPS>`（`30..1000`），大小写无关；非法值回退 `off` 并记录 `ngx_dlssg config_warn reason=mode_invalid raw=...`）。仅在 `FbBackend=ngx` 且 NVIDIA RTX 显卡上生效：启动期预检（NGX 后端 / NVIDIA 厂商 / 外部 Streamline 冲突 / 本地 `<BridgeDir>\..\NVIDIA\Streamline\` 下 6 个 DLL 与 `sl.interposer.dll` 版本 `2.14.16.`）通过后，交换链创建改用 D3D12 代理与 Streamline 升级设备/队列/工厂/交换链，超分经 `Ngx12Backend` 共享同一 `ID3D12Device`（绝不回落 D3D11 `NgxBackend`），同步 Present 驱动 DLSS-G（`on`/`1`/`2x` 为 2x 固定倍率，`3x`..`6x` 为固定多帧生成，`dynamic`/`dynamic:<FPS>` 为官方动态多帧生成，均按 `slDLSSGGetState()` 返回的 `numFramesToGenerateMax` / `bIsDynamicMFGSupported` 运行期钳制或回退 2x，设置失败时先安全回退 2x）并让 `NgxReflex` 自动退让（`ngx_reflex yield reason=ngx_dlssg`，由 Streamline `sl.reflex` 接管，自 `5509a51` 起支持 `eLowLatency` / `eLowLatencyWithBoost` 透传与 OSD `On ↔ Boost` 运行期热切）。已支持 Depth/MV/HUDLess 垂直翻转（与 `Ngx12Backend` dispatch 融合）、HDR10 与 SDR 交换链的 2D `UIAlpha` 捕获（启用 Preset B / UIR，缺失时自动回退 Preset A）、官方状态跃迁单帧 `reset` 补发与 `DLSSGState` 能力日志、通过语义解析原生相机并向 Streamline 填充真实 `cameraViewToClip` / `clipToCameraView` / `clipToPrevClip` / `prevClipToClip` 与正交归一基向量（含 `Camera-Centred` 双精度重投影、与 `TemporalResetTracker` 同锁同 epoch 的历史守卫及失败 fail-open 回退单位阵）、以及 `ExitProcess` 前按 Streamline 契约执行 `slShutdown`；并对喂给 DLSS-G 的已翻转运动矢量原地派发去量化 CS，用无量化 `R32_FLOAT` 深度经 `clip_to_prev_clip` 重投影得到解析相机运动矢量，仅在差值落在 10-bit 量化误差带内时替换静态世界 MV（动态物体与失败路径 fail-open 保留原值），消除 4K 转动镜头时天空/山体/石板地的等距斜向条纹拉丝。不再读取 `OptiScaler.ini` 做冲突退让（仅按自身 `NgxDlssg` 开关与客观硬件/外部 Streamline 门禁决定挂载，与原生 DLSS-G 游戏行为一致）；若需使用 OptiScaler 自有 OptiFG 或避免 `FGOutput=DLSSG` 双 Streamline 嵌套，由用户手动设为 `NgxDlssg=off`。与上游 `FfxFrameGen` 互斥（DLSS-G 优先），任一阶段失败 fail-open 回退原生 D3D11。

**已实机验证（E2，2026-12-20 ~ 2026-12-24，4K 3840x2160）**：

1. **桥原生 NVIDIA DLSS-G 基线通过（HDR10 `format=24`）**：`d3d12_proxy_swapchain mode=streamline`、`ngx_dlssg activated`、`ngx_reflex yield reason=ngx_dlssg`；持续 `ngx_dlssg state status=0 presented=2 mode=eOn`（`eval_fail_total=0`），`uialpha_captured w=3840 h=2160`，画面目视确认无异常。
2. **SDR 2D `UIAlpha`（Preset B）与 HDR10 回归通过（`ec96fa2`）**：SDR（`format=29 real_format=28`）日志 `uialpha_captured w=3840 h=2160 src=sdr_bb`、`presented=2 mode=eOn`（5,376 帧，0 错误，`sl_shutdown_before_exit res=0`）；HDR10 回归 `uialpha_captured w=3840 h=2160` 正常、`sl_shutdown_before_exit res=0`。
3. **官方状态跃迁单帧 `reset` 与 `DLSSGState` 能力日志通过（HDR10 `format=24`）**：日志输出 `ngx_dlssg caps mode=eOff max_gen=1 dyn_mfg=0 vsync_sup=1 min_dim=100 vram_mb=0`（每交换链 1 次）、`temporal_reset reason=first`、`temporal_reset reason=discontinuity`，完成 `3840x2160 ↔ 2560x1440` 切换与 `7,168` 帧运行无异常、`sl_shutdown_before_exit res=0`（`dims_or_fmt` 与 `uir_switch` 仅 E1 单测覆盖，本次实机未命中对应日志行）。
4. **真实相机矩阵与位姿通过（HDR10 `format=24`，开发版 DLSS-G Visualizer 验证）**：日志输出 `transparent_jitter_installed ... force=1`（`calls_total=15360 overridden_total=15360`，安装顺序冲突已消除）、`dlssg_camera_offsets valid=1 ... hook_ok=1`、`ngx_dlssg camera_matrices_active near=0.250000 far=600.000000 fov_rad=0.785398 aspect=1.777778 prev_reproj=0`，15,360+ 帧全程 0 次 `camera_matrices_fallback` 与 ASCD 告警、`sl_shutdown_before_exit res=0`；DLSS-G Visualizer `Test - Camera ClipToPrevClip Matrix`（仅运动角色/大幅动作高亮，静态场景不高亮）与 `Test - Motion and Camera Vectors`（与相机运动方向匹配）目视通过。
5. **OptiScaler 冲突退让与 `FGInput = dlssg` 消费通过**：`optiscaler_framerate_limit` 与 `optiscaler_fg_output` 退让回退原生 D3D11 零崩溃；`FGInput = dlssg` + `FGOutput = xefg` 成功接收桥输入（4,551 次 `XeFG_Dispatch`、13,459 次 `FGPresent`、0 错误、正常退出）。（注：2026-12-23 后已移除 `NgxDlssG` 对 `OptiScaler.ini` 的预检退让，不再因 `OptiScaler.ini` 残留键停用 DLSS-G，`FGInput = dlssg` 消费不受影响）。
6. **静态世界 FP32 运动矢量去量化通过（HDR10 `format=24`，生产版 DLL）**：日志输出 `transparent_jitter_installed ... force=1`、`dlssg_camera_offsets valid=1 ... hook_ok=1`、`ngx_dlssg camera_matrices_active near=0.250000 far=600.000000 fov_rad=0.785398 aspect=1.777778 prev_reproj=0`、`ngx_dlssg mv_dequant_active w=3840 h=2160`、`sl_shutdown_before_exit res=0`，全程 0 次 `mv_dequant_failed` 与 0 次 `dequant_mv_shader_failed`；4K 大世界快速转视角目视确认天空/山体斜向条纹拉丝消除、角色/精灵运动正常、超分画面无异常。
7. **相机钩子锁争用与易失寄存器修复通过（HDR10 `format=24`，生产版 DLL，含真实相机矩阵与运动矢量去量化全量回归）**：`Il2CppCallSiteHook` 在仅 DLSS-G 相机矩阵启用时跳过 `on_camera_enter` 未使用的 256B SEH 浮点拷贝与 `g_camera_mutex`，改用无锁 8 槽 seqlock 原子表传递托管 `Camera*`，并扩展 `build_camera_stub` 完整保存/恢复 `rcx/rdx/r8/r9` 与 `xmm0..xmm3`。全量实机日志输出 `transparent_jitter_installed ... force=1`、`dlssg_camera_offsets valid=1 ... hook_ok=1`、`ngx_dlssg camera_matrices_active near=0.250000 far=600.000000 fov_rad=0.785398 aspect=1.777778 prev_reproj=0`（0 次 fallback）、`ngx_dlssg mv_dequant_active w=3840 h=2160`（0 次 `mv_dequant_failed` / `dequant_mv_shader_failed`）、`dlssg_camera_hook_stats camera_calls=1024 render_calls=1024 native_faults=0`、`ngx_dlssg state status=0 presented=2 mode=eOn`、`sl_shutdown_before_exit res=0`；用户确认画面正常、GPU 恢复跑满且消除 128 FPS 锯齿（修复了 `39ba367` 引入的 GPU 利用率下降回退；未做 PresentMon 外部工具定量采集，不宣称额外帧率收益）。
8. **官方 MFG 路由与 RTX 40 安全钳制/回退通过（HDR10 `format=24`，生产版 DLL，RTX 4070 SUPER）**：实机三轮单变量验证——① `NgxDlssg=on`（2x 零回归）：落 `caps mode=eOff max_gen=1 dyn_mfg=0 vsync_sup=1 min_dim=100`，稳态 `ngx_dlssg state status=0 presented=2 mode=eOn gen=1`，`camera_matrices_active` / `uialpha_captured w=3840 h=2160` / `mv_dequant_active w=3840 h=2160` / `dlssg_camera_hook_stats camera_calls=4096 render_calls=4096 native_faults=0` 正常，无 `mfg_*` 日志（`on` 不探测）；② `NgxDlssg=4x`（固定倍率钳制）：加载页同口径能力探测，首 3D 帧单次输出 `ngx_dlssg mfg_clamped requested=4x effective=2x max_gen=1`，稳态 `state status=0 presented=2 mode=eOn gen=1`；③ `NgxDlssg=dynamic:120`（动态 MFG 回退）：无 `config_warn reason=mode_invalid`，首 3D 帧单次输出 `ngx_dlssg mfg_fallback requested=dynamic effective=2x dyn_mfg=0`，稳态 `state status=0 presented=2 mode=eOn gen=1`，相机矩阵/UIAlpha/MV 去量化与相机钩子计数（`camera_calls=1024 render_calls=1024 native_faults=0`）均正常；三轮均无禁用锁存，`sl_shutdown_before_exit res=0`。
9. **Present 帧级多实例交棒、UIAlpha 备选输出与 MV 去量化钳位带收紧（2026-12-24，HDR10 `format=24`）**：`5e4e78d` 将多实例活性由 200 ms 墙钟改为成功 Present 帧差 + 同帧绘制次序交棒后，角色界面进出 12 轮日志显示进入 12/12 次 0 帧交棒（`prev_pdiff=1 prev_ord=1 self_pord=2`，`prev_age_ms=15~31 ms`，`passthrough_total` 每次仅 +2），`mode=eOn` 全程保持，不再出现旧版 ~200 ms `eOff` 空窗；`759cdf7` 让 `on_draw3_candidate` / `on_sdr_blit_pre` 接受同帧 passthrough 备选输出后，角色界面进出 7 轮日志中 `temporal_reset reason=uir_switch` 由每次进入 2 行（~306 ms 停顿）降为 0 行，重叠首帧至交棒约 20~22 ms；`9954001` 收紧静态世界 MV 去量化钳位带（`lo=1.0*q1+(0.35/w,0.35/h)`、`hi=1.75*q1+(0.75/w,0.75/h)`），4K HDR10 日志确认 `mv_dequant_active w=3840 h=2160`、`mode=eOn` 全程保持、无 `DXGI_ERROR`/`device_removed`/fence 超时，用户目视确认静态世界平移无量化阶梯/闪烁、行走/待机角色与动态物体边缘无局部撕裂。
10. **静态世界 FP32 运动矢量去量化扩展至 DLSS SR（2026-12-25，`00867a5`，HDR10 `format=24`）**：在 `NgxDlssG.h` 提取纯数学助手（`is_identity_reprojection`、`dequantize_static_upscale_mv_pixel`、`UpscaleCameraTracker`）并于 `FbShaderSource.h`/`NgxShaders.{h,cpp}` 新增 `32×8`（4px/thread）D3D11 去量化 CS，接入 `Ngx12Backend` 与 `NgxBackend`（跳过已升格 16-bit MV 与 `NgxDepthScale != 1`，静止相机 CPU 快路径跳过，失败与动态物体 fail-open 保留原值），并放宽 `Dx11FsrBridge.cpp` 相机钩子门控覆盖纯 D3D11 NGX 路径。E1 通过硬件 D3D11 Debug Layer 逐像素比对、6 道 NGX 门禁、`NgxDlssGTest` 与 `ctest` 18/18；E2 4K HDR10 实机三轮通过：纯 D3D11 `NgxBackend`（`NgxDlssg=off`，`17,410` `DISPATCH_OK`、`camera_calls=15363 native_faults=0`、0 报错、画面正常）、`Ngx12Backend`+`NgxDlssg=on`（`10,240` `DISPATCH_OK`、`camera_calls=10241 native_faults=0`、0 报错、画面正常）及临时 `NgxLogLevel=2` 取证确认输出 `ngx12_core sr_mv_dequant_active w=1920 h=1080`（未做 PresentMon 定量帧率采集，不宣称额外 FPS 收益）。
11. **半透明丝带/裙摆 1/4 JFA 前景深度补全前移至 DLSS SR 共享深度（2026-12-25，`07f30ec`，默认关 `NgxClothDepthRepair=0`）**：新增可选开关 `NgxClothDepthRepair`（`[Dx11FsrBridge]`，默认 `0`=关、`1`=开；已同步 `load_config`、`Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`），在 `FbShaderSource.h`/`NgxShaders.{h,cpp}` 新增 bottom-up 1/4 分辨率 JFA Seed/JFA/Apply CS（含可选 `WITH_FLIP_DEPTH` 双 UAV 变体与独立故障熔断），接入 `NgxBackend` 与 `Ngx12Backend`（懒建并缓存 `X32_TYPELESS_G8X24_UINT` stencil SRV，在 MV 去量化与 DLSS SR 评估前修补共享深度）；`Ngx12Backend` 开启 DLSS-G 时若本帧融合翻转则双 UAV 写回翻转深度并经 `FfxBackend` → `NgxDlssG::note_dispatch_fusion` 跳过重复 JFA（保留独立 `dispatch_dequant_mv` 兜底）。E1：硬件 D3D11 Debug Layer 像素 Oracle 20/20 用例 `cases_bad=0 total_dbg_bad=0`、`build-package-bridge --clean-first` 0 warning/error、`ctest` 22/22（`NgxDlssGTest 1361/0`、`Ngx12BackendTest 347/0`、`NgxReflexTest 506/0`、G4 `172/0`、G5 `19/0` + `--selfcheck 0`）、`DLSSG=OFF`/`NGX=OFF` 0 warning/error；E2 4K HDR10 两轮通过：D3D11 `NgxBackend`（`FbFrameGen=0`，`NgxClothDepthRepair=1`，临时 `NgxLogLevel=2` 确认 `ngx_core sr_cloth_depth_repair_active w=3840 h=2160`、`eval_fail_total=0`、0 报错、画面正常）、`Ngx12Backend`+DLSS-G（`FbFrameGen=1`，`NgxClothDepthRepair=1`，确认 `ngx12_core sr_cloth_depth_repair_active w=3840 h=2160 flip_shared=1`、`ngx_dlssg cloth_depth_repair_skipped reason=sr_shared`、`gen=4096 DISPATCH_OK`、`native_faults=0`、`sl_shutdown_before_exit res=0`、0 报错、画面正常；未做 PresentMon 定量帧率 A/B，不宣称额外 FPS 收益）。
12. **Streamline `sl.reflex` Boost 与 OSD `On ↔ Boost` 运行期热切（2026-12-26，`5509a51`，HDR10 `format=24`）**：移除 `NgxDlssG.cpp` 的 `boost=false` 硬编码，新增 `set_reflex_boost()` / `is_reflex_boost()` 并在启动与 `on_present_pre()` 下发 `sl::ReflexMode::eLowLatencyWithBoost` / `eLowLatency`；`NgxReflex` 与 OSD 同步支持 `On ↔ Boost` 热切及状态栏显示 `NVIDIA Reflex (On)` / `(Boost)`（涉及 `Off` 仍需重启）。E1：`build-package-bridge --clean-first`、`ctest` 22/22（`BridgeOsdTest 114/0`、`NgxReflexTest 515/0`、`NgxDlssGTest 1373/0`）、`DLSSG=OFF`/`NGX=OFF` 0 警告；E2 4K HDR10 + DLSS-G 实机日志确认 `live_reflex_boost backend=streamline boost=1` → `ngx_dlssg live_reflex_opts mode=boost res=0` 与 `boost=0` → `mode=on res=0`，`gen=5120 DISPATCH_OK`、`presented=2 mode=eOn`、0 失败/超时、`sl_shutdown_before_exit res=0`（未做外部工具延迟 A/B；原生 NVAPI 路径 `On ↔ Boost` 热切见 §19 未实机）。
13. **SDR `on_sdr_om_set_render_targets` 16 槽 RTV 指针缓存（2026-12-26，`4a4bc07`，SDR `format=29 real_format=28`）**：在 `NgxDlssG.h` 新增纯逻辑 `SdrRtvBbCache`（2 槽后缓冲 RTV + 16 槽非后缓冲 RTV 环形缓存，随 `backbuffer_tex` 变化自动失效且严格互斥），在 `on_sdr_om_set_render_targets()` 命中时跳过 `GetResource`/`Release` 并在 `clear_bb_srv=true` 重置、设备切换与退出边界经 `g_sdr_rtv_cache_clear_req` 清空（保留跨帧命中）。E1：`build-package-bridge --clean-first`、`ctest` 22/22（`NgxDlssGTest 1474/0`）、`DLSSG=OFF`/`NGX=OFF` 0 警告；E2 4K SDR 实机日志命中 `ngx_dlssg uialpha_captured w=3840 h=2160 src=sdr_bb`、`gen=5120 DISPATCH_OK`、`presented=2 mode=eOn`、0 `uir_switch`、0 报错、`sl_shutdown_before_exit res=0`。

**未验证 / 后续待办（NOT VERIFIED）**：

1. **`DLSSGFlags::eEnableFullscreenMenuDetection` 评估**：当前仅设 `eRetainResourcesWhenOff`，尚未单变量实机评估全屏菜单检测标志对大地图/角色界面切换伪影的影响。
2. **`FGOutput = DLSSG` 双 Streamline 嵌套**：同时加载桥与 OptiScaler 各自 `sl.interposer.dll` 时，切入 `eOn` 后触发 GPU 围栏 500 ms 超时与画面定格（移除 `OptiScaler.ini` 预检退让后该路径不再由桥自动拦截，当前缓解方式为使用 OptiScaler OptiFG / `FGOutput = DLSSG` 时手动设 `NgxDlssg=off`，同原生 DLSS-G 游戏）。
3. **其余未覆盖项**：`dims_or_fmt` 实机日志观测（`uir_switch` 已在上列第 9 项实测消除）、多分辨率/窗口/全屏长会话稳定性、外部工具（PresentMon）性能/延迟 A/B（不声明帧率或延迟收益）、发布包未自动拉取 Streamline 运行时、RTX 40 已实机验收 `on`（2x）零回归与 `4x` 钳制 / `dynamic:120` 回退 2x 并分别输出 `mfg_clamped` / `mfg_fallback`，但 **RTX 50 真多帧生成（`3x`..`6x`）、`eDynamic` 实际运行效果与 `mfg_set_options_fallback` 设置失败回退** 暂无 RTX 50 硬件做 E2 验收（仅 E1 单测覆盖），标为 **NOT VERIFIED**；游戏内菜单开关、`NgxDlssg` opt-in 键不进部署脚本 `$configValues`（仅在 `$ini`/`$defIni` 用 `Set-IniValueIfMissing` 补缺）、NGX 编入但 DLSS-G 未编入时回退 `dlssg_not_compiled`。

**推进需要什么**：1) 按需单变量评估 `eEnableFullscreenMenuDetection`；2) 如需面向普通用户默认启用，补齐 Streamline 运行时获取分发与外部工具性能 A/B 评估（`NgxClothDepthRepair` 若拟默认启用需补做画质/性能 A/B）。

**相关代码位置**：`Dx11FsrBridge/NgxDlssG.h`、`Dx11FsrBridge/NgxDlssG.cpp`、`Dx11FsrBridge/NgxDlssGTest.cpp`、`Dx11FsrBridge/FbShaderSource.h`、`Dx11FsrBridge/NgxShaders.h`、`Dx11FsrBridge/NgxShaders.cpp`、`Dx11FsrBridge/Il2CppCallSiteHook.h`、`Dx11FsrBridge/Il2CppCallSiteHook.cpp`、`Dx11FsrBridge/Il2CppCallSiteHookTest.cpp`、`Dx11FsrBridge/FfxBackend.h`、`Dx11FsrBridge/D3D12SwapChainProxy.h`、`Dx11FsrBridge/D3D12SwapChainProxy.cpp`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/NgxBackend.h`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/FfxBackend.cpp`、`Dx11FsrBridge/NgxReflex.h`、`Dx11FsrBridge/NgxReflex.cpp`、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`load_config`、`ngx_dlssg_conflict_probe`、`hooked_factory2_create_swap_chain_for_hwnd`、`hooked_draw_indexed`、`hooked_om_set_blend_state`、`hooked_om_set_render_targets*`、`DllMain`）、`Dx11FsrBridge/Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`、`.github/workflows/compile-check.yml`、`.github/workflows/build-release.yml`。

---

## 21. DLSS-G 帧生成路径性能改动的实机与性能验证未完成

**现状**：2026-12-21 有一批内置 DLSS-G 帧生成路径性能改动（`present_streamline` 1/256 采样剖析与翻转 CS GPU 时间戳、`slDLSSGGetState` 采样门控、`slDLSSGSetOptions` 值语义脏检查与 Preset A 锁存、同帧池快照复用、`on_draw3_candidate` CS 状态 RAII、Depth/MV 预处理翻转融合、HUDLess 翻转融合与 SDR `output_srv` 直读）。**E2 首轮已发现并回退**：同场景 4K DLSS-G 172→164 帧的回退由 `present_streamline` 延迟 `Wait(next_v_post)` 引起（单独关闭该改动恢复 173~174 帧），已在提交 `5ec3e1c` 回退该项。回退后同场景复验 173~174 帧，与基线 172~173 持平（差<1%，未测出可测收益）。后续阶段一：已定位 `ngx_dlssg_prof` 无输出的根因并修复（MSVC 19.52 /O2 将 `(prof_frame_n & 255u) == 0u` 误优化为整 64 位 ==0；改 uint32 窄化掩码，提交见 `git log --grep=ngx_dlssg_prof`）；4K 诊断构建 117 窗实测 `flip_ui_us` 均 68.22 µs、`flip_dm_us`/`flip_hudless_us` 为 -1（融合路径生效，原翻转 CS 未调用），`get_state` 173 次均 0.53 µs、`set_options` 7 次均 8.57 µs；延迟等待回退后 `d3d12_proxy_prof` 的 wait_* 全 0。Windows GPU Engine 计数器 93.59%（5×1s）指向 B 类。**第一次提权 PresentMon 抓帧无效（已作废）**：Start-Process powershell -Verb RunAs 弹窗使游戏失焦（146/192 fps）。改为 PresentMon -Verb RunAs -WindowStyle Hidden + 采前采后 GetForegroundWindow 确认焦点仍在 YuanShen 后，3×2s 重采：B(UIR on) 173.47 fps、FrameTime 5.765 ms、GPUBusy 5.739 ms（差 0.026 ms=0.45%）、GPUWait 0.033 ms → B 类确认；A(UIR off) 174.73 fps（+1.27 fps/+0.73%，<1% 门槛）；BufferCount4 173.49 fps（无差）。Nsight Systems 未安装，时间线未看。后续按任务书 B 类分支（方案2）降本：P2/P3 已融合（`flip_dm_us`/`flip_hudless_us`=-1），唯一剩余的 4K 额外 pass 为 UIAlpha CS（68.4 µs）。`kFlipUiAlphaHlsl` 由 8×8 单像素/线程改为 32×8、每线程 4 个隔 32 列像素（`SV_GroupID`/`SV_GroupThreadID`；Dispatch `ceil(w/128),ceil(h/8)`）；最终 diff 重测 39 个完整窗/9984 样本均值 27.064 µs（−41.336 µs/−60.4%），GPU 探针 12 尺寸旧/新逐字节 `diff_bytes=0`、CPU 期望精确 0 失配、D3D11 Debug Layer 通过；六门全绿。无诊断构建同场景 3×2 s PresentMon：8×8 173.557 fps → 32×8 173.513 fps（−0.025%），FrameTime 5.762→5.763 ms、GPUBusy 5.755→5.753 ms → 端到端未测出可观测收益；按 GPU timestamp 门槛（≥15% 且 ≥20 µs）合入，不宣称 FPS 收益。

**影响**：其余各项改动的实际 GPU 收益与实机稳定性没有 E2/E3 证据；原审计 P7 的 100 µs 启动门槛在阶段一 68.22 µs 未达，用户要求按任务书 B 类继续后，做了单变量线程组/访存 A/B 并合入（未改写审计原文）。阶段一测得 `flip_ui_us` 均 68.22 µs（约 0.59% of 11.6 ms 帧）；`flip_dm_us` / `flip_hudless_us` 原翻转 CS 已被融合路径绕过，无原始耗时可采。

**推进需要什么**：B 类方案2 的 UIAlpha 降本已实测并合入；仍缺其它改动各自的 E3 证据（`slDLSSGGetState` 门控、`slDLSSGSetOptions` 脏检查、同帧池快照复用、CS 状态 RAII、P3/P2 融合的单独 GPU 收益）、4K 无诊断长期稳定性与 D3D11 Debug Layer 全程、Nsight Systems 时间线（本机未安装）。

**相关代码位置**：`Dx11FsrBridge/D3D12SwapChainProxy.cpp`、`Dx11FsrBridge/NgxDlssG.cpp`、`Dx11FsrBridge/NgxDlssG.h`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/NgxShaders.cpp`、`Dx11FsrBridge/FbShaderSource.h`、`Dx11FsrBridge/FfxBackend.cpp`。

---

## 22. issue #29 后续：TextureLoader 失败终态已落地，但 `.dds↔.gdds` 回退、性能骤降与多设备覆盖仍缺

**现状**：2026-12-21 已把 `TextureLoader` 的加载失败 / `max_texture_side` 跳过改为 per-(hash, device) 终态（`ReplacementEntry::load_states`）：`ExecuteLoadTask` 失败后在 `g_lock` 内按设备记 `Failed`/`Skipped`，只有首次转换在锁外打一行 `[fail]`/`[skip]`；`HookCreateTexture2D` 的 `need_load` 与 `HookSetShaderResourcesCommon` 的 `need_reload` 对终态设备不再 `EnqueueLoad`，绑定时在锁外 `ActiveRemove`，终态 hash 的新原纹理不再 `ActiveAdd`。本机 E2（`EnableTextureLoader=1`，把 Mods 目录的 3345 个 `.dds` 临时改名 `.gdds`）：修前 48.704 s 230,308 条 `[fail]` / 41,461,212 B → 修后 35 条（=35 个不同 hash =35 个 (hash,device) 对，含修前 27 个 hash 全覆盖），日志 11,083 B，无 `[HIT]`/`[srv]`；正常回归（恢复 `.dds`）新 DLL `[HIT]=20`、`[srv]=11`、`[fail]=0`（同场同法旧 DLL 19/10/0）；`max_texture_side=1` 的 skip 分支 17 条 `[skip]` / 17 hash / 无重复。

**仍待解决**：
1. **`.dds` ↔ `.gdds` 扩展名回退未做**（issue #29 的期望 1）：ini 写 `.dds`、磁盘只有同名 `.gdds` 时现在只是不再重试/刷日志，这些 hash 仍 `bound=0`，mod 不生效。`mod_ini.cpp` 的 `e.dds_path = dir + L"\\" + filename` 仍原样拼路径；本机没有真实 GDDS 样本（复现用的 `.gdds` 只是把 `.dds` 改名，内容仍是 DDS），无法做 E2。推进需先决定是否自动回退（及是否双向），再在解析或加载前探测扩展名存在性，并用真实 GDDS 文件做 E1/E2。
2. **“GPU 占用与帧率骤降”未复现**：本机修前复现只有日志风暴；`ffx12_instance` 转场后稳态 85.24/s vs 未启用 TextureLoader 基线 86.19/s（−1.1%），没有采 GPU 占用计数器 → NOT VERIFIED。推进需：在报告者相同的 2560×1440 输出 / 2048×1152 渲染或 Windows GPU Engine 计数器下做同场景 A/B；不得把“日志风暴已复现”写成“性能骤降已复现”。
3. **多设备 / 并发 / 显存淘汰重载 / observe_only 未实机覆盖**：本轮 E2 仅单设备。per-(hash, device) 终态、设备不匹配分支不触碰终态、成功不覆盖终态、淘汰后仍可重载均只有代码审核（E0）；无实机用例。并发同步加载仍可能两个线程各做一次文件 I/O（最多两次，日志只一次），按 D3D11 immediate context 单线程约定接受。
4. **终态槽位每次绑定仍会重复 `ActiveRemove`**：若同批还有其它成功替换资源使 `g_activeCount>0`，每次绑定仍会对终态 slot 取 `g_activeMutex` 并线性扫（首次已移除后为 no-op）。比修前的同步加载/写盘小得多，属已知取舍；优化需一次性标记或 `ActiveRemove` 前置 `g_activeCount==0` 快返。
5. **`EnqueueLoad` 早退不置终态**：`!device` / `!loader` / `gdds_enabled=0` / `gdds::Failed()` 的 early return 不写 `load_states`；无日志风暴、无文件 I/O，已知 MINOR，本轮不做。
6. **`[stat]` 的 `active=0` 未取得**：本轮只能 `stop_game` 强停（进程提升权限，普通关闭请求/输入均不可用），无 `[stat]` 行；`active` 归零/极速通道恢复只有代码与日志推断，标 NOT VERIFIED，缺正常退出条件。

**推进需要什么**：1) 先决定是否做 `.dds↔.gdds` 回退并准备真实 GDDS 样本；2) 做 GPU 计数器/同分辨率 A/B 证明性能后果；3) 多设备/淘汰/observe 回归按需补 E2；4) 评估 `ActiveRemove` 重复扫描与 `EnqueueLoad` 早退终态是否单独改；5) 如需验证 `[stat]`，先找到可正常退出的测试路径。

**相关代码位置**：`TextureLoader/TextureLoader.cpp`（`ReplacementEntry::load_states`、`FindLoadState` / `LoadStateBlocksDevice` / `SetLoadState`、`ExecuteLoadTask`、`HookCreateTexture2D`、`HookSetShaderResourcesCommon`、`EnqueueLoad`）、`TextureLoader/mod_ini.cpp`、`TextureLoader/dds_loader.cpp`、`TextureLoader/ARCHITECTURE.md`。

---

## 23. `NgxMvPrecisionUpgrade`（NGX 专用 16-bit MV/RT 池精度升格，opt-in 默认 `0`）：HDR10 + `Ngx12Backend` + DLSS-G 路径已通过 E2，SDR / D3D11 NGX / 关闭分支仍待实机覆盖

**现状**：2026-12-24 落地 NGX 专用 opt-in 配置键 `NgxMvPrecisionUpgrade`（默认 `0` = 关；`[Dx11FsrBridge]` 段内读取；`Dx11FsrBridge/Dx11FsrBridge.package.ini` 第四节 NGX 专用；`scripts/Deploy-Bridge.ps1` 走 `Set-IniValueIfMissing` 在 live ini 与 default_config 双侧补默认 `0`，不覆盖用户手改）。仅在 `DX11FSRBRIDGE_ENABLE_NGX` 编译守卫内生效，且运行期要求 `ffx12::backend() == ffx12::BackendKind::Ngx`（`FbBackend=native` 或非 RTX `auto` 永不升格；`Dx11FsrBridge/FfxBackend.cpp` 零改动）。开启时在 `ID3D11Device::CreateTexture2D` 将原神 motion/color 共享池（`DXGI_FORMAT_R10G10B10A2_TYPELESS`、`bind=0x28(SRV|RT)`、`misc=0`、默认 usage、`cpu=0`、1 mip / 1 array / 1 sample、`w>=640 && h>=360`）升格为 `DXGI_FORMAT_R16G16B16A16_UNORM (11)`，通过 `CreateSRV/UAV/RTV` 钩子（vtable 槽位 7/8/9）把 `23/24` 视图重映射为 `11`；`Mv16TrackToken`（`SetPrivateDataInterface` 无锁令牌）随纹理销毁回收 256 槽登记表，满表（`insert` 失败）与创建失败均按原始 `desc` 重建 fail-open。`NgxDlssG` 检测到 `fmt=11` motion 时跳过 10-bit `kDequantMvHlsl`（`ngx_dlssg mv_dequant_skipped reason=mv16_unorm`）。`Ngx12Backend` / `NgxBackend` / `NgxDlssG` 均已适配 `fmt=11`。

**已实测（E1 / E2）**：
- **E1**：六道离线门禁 G1–G6 全绿；`DX11FSRBRIDGE_ENABLE_NGX=OFF` 独立构建 0 错误 / 0 未引用符号告警；`MvPrecisionUpgradeTest` 与 `Ngx12BackendTest` 通过；独立前置审核与独立代码审核均为 `PASS_WITH_NOTES`（`§3.6` 九项全 `PASS`）。
- **E2（2026-12-24，RTX 4070 SUPER，4K HDR10，`NgxMvPrecisionUpgrade=1`，`NgxDlssg=on`，`9,216` dispatches）**：`ngx_mv_precision_upgrade enabled=1 fmt=23->11`；跨 2 个场景共升格 8 张纹理（6×3840×2160 + 2×1920×1080，全部 `tracked=1 token=1`）；场景切换回收槽位 1/3 并被新纹理复用（验证无锁 CAS 回收与 ABA 安全）；`fallback=original` / `fallback=tracker_full` / `view_fail` / `unexpected_view` 均为 0；`fsr2_id_sig fmts=c11/d19/m11/o0_48/o1_23`；`ngx12_core create_feature ok=1`；`ngx_dlssg mv_dequant_skipped reason=mv16_unorm` 生效；`dlssg_camera_hook_stats native_faults=0`；`sl_shutdown_before_exit res=0`；画面正常。
- **原型轮 16-bit 精度自证（E2）**：开启同机制升格后读回统计角色与世界 `off10_pct=98.8%~99.2%`、`mean_err10=0.331~0.346`，连续 1-LSB 16-bit 步进；DLSS-G Visualizer `Test - Depth/MVec Alignment` 确认角色网格状假边缘消失。

**仍待解决 / 未验证**：
1. **SDR 会话与 D3D11 `NgxBackend` / 纯 DLSS SR 路径未做 E2**：当前 E2 仅覆盖 4K HDR10 + `Ngx12Backend` + DLSS-G 路径；SDR（`NgxPqChain` 自动旁路）与 `NgxDlssg=off`（含 D3D11 `NgxBackend`）仅有 E1 单测/审核覆盖，缺实机 E2。
2. **`NgxMvPrecisionUpgrade=0` 默认关闭分支回归局未单独跑**：E1 已验证 `=0` 时不挂槽位 `7/8/9`、不进入升格分支；本轮部署测试只跑了 `=1`，缺一局 `=0` 实机回归确认零异常。
3. **显存成本与长跑稳定性未量化**：4K 下 `fmt=23` (4 B/px) → `fmt=11` (8 B/px) 约增加 ~200 MB 显存（估算，非实测）；未做长会话显存曲线观测，也未做 PresentMon A/B（不得声称帧率收益）。
4. **已知 MINOR（不阻塞放行）**：三类视图钩子共用 `g_mv16_view_fail_logged` / `g_mv16_unexpected_view_logged` 前 8 条配额；`NgxDlssG` 在 `dispatch_dequant_mv` 门控内每帧调 1 次 `fi->motion->GetDesc(&md)`；诊断构建下极罕见 `tracker_full` 分支未复位 `effective_desc = desc`；`SetPrivateDataInterface` 失败保持 `tracked=1` 时若释放地址被非 `CreateTexture2D` 资源复用并请求 `R10G10B10A2` 视图存在理论误重映射风险；未改动 `FfxBackend.cpp` 的 `g_backend` 为非原子既有变量（依赖 `route_from_d3d11_device` 先于 RT 池创建的时序）；`NgxMvPrecisionUpgrade=1` 且 `FbBackend=native` 时仍挂空转钩子（运行期严格拒绝升格）。

**推进需要什么**：
1. 补跑 SDR 会话、纯 DLSS SR（`NgxDlssg=off`，含 D3D11 `NgxBackend`）实机 E2，以及 `NgxMvPrecisionUpgrade=0` 回归局。
2. 视上述 E2 结果再评估是否将默认值由 `0` 调整为 `1`（需先有 SDR / D3D11 NGX / 长跑与显存观测数据）。
3. 若后续处理 MINOR，可在不改动 `FfxBackend.cpp` 的前提下拆分三类视图的限频日志计数、缓存 motion 格式、诊断分支 `tracker_full` 复位 `effective_desc = desc`。

**相关代码位置**：`Dx11FsrBridge/MvPrecisionUpgrade.h`、`Dx11FsrBridge/MvPrecisionUpgradeTest.cpp`、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`mv_precision_tracker`、`Mv16TrackToken`、`hooked_create_texture_2d`、`hooked_create_srv`/`hooked_create_uav`/`hooked_create_rtv`、`need_mv_precision_view_hooks`、`load_config`）、`Dx11FsrBridge/Ngx12Backend.h`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/Ngx12BackendTest.cpp`、`Dx11FsrBridge/NgxDlssG.cpp`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/Dx11FsrBridge.package.ini`、`scripts/Deploy-Bridge.ps1`。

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

## 47. N 卡 DLSS-G 前台/切回掉帧（已修复；逐帧占位 Present 会干扰浮窗读数，当前切换为仅建链策略待补长时回归）

**现状（实机，2026-12-31）**　开启垂直同步、DLSS-G 2×，目标显示帧率 153 FPS，正常基础帧率约 76.5 FPS。此前在长时间切后台再切回并传送、或前台频繁传送/转视角后，基础帧率跌至 ~68 FPS 且 GPU 占用偏低，重启游戏后恢复。根因现已通过多轮零丢包双 Provider ETW（DxgKrnl + D3D11 + CPU 调用栈）与单变量隔离实验定位并修复，前台 2× DLSS-G（含 Reflex、ReShade、RTSS）频繁传送复测已恢复满帧。

**根因定位（已实证）**　逐项单变量隔离排除 ReShade（彻底未加载仍复现）、RTSS/`d3d11on12`（`Device/DC_Start=1` 仍复现）、NVCP 线程优化（仍创建驱动工作线程并退化）、Streamline/DLSS-G（`fg=0` 仅启代理 `D3D12SwapChain=1` 仍复现）、Reflex `dev=d12`（`FbLowLatency=off` 仍复现）及 `present_sync` 队首跨 API 围栏等待（消除后仍复现）后，确认主因是：D3D12 代理模式下原神的 D3D11 设备从未调用原生 `IDXGISwapChain::Present()`，导致 NVIDIA 用户态驱动（`nvwgf2umx.dll`）的动态 VB/IB 重命名池在频繁传送周转后耗尽，退化为 `d3d11.dll!CResource::Map` 长阻塞（6.0–6.5 s / 10 s）、`DxgKrnl/Unlock` 风暴（最高 47,288 / 10 s）、私有 90–110 KB 重命名分配风暴与驱动工作线程 `SleepEx` 自旋（占核 79%–85%）。

**已合入修复**

- `8d45d02` 曾将 `mode=streamline` 的 `Wait(next_v_post)` 延后至下一帧超分派发前。针对同点位测得的帧率下降，`2715021` 调整了 `decide_sync_post_wait`。DLSS-G 和 XeFG 在 `Present()` 返回、`Signal(next_v_post)` 成功且围栏尚未完成时立即向 D3D11 提交等待。`mode=sync` 和 `ffx_fg` 保留原有的 `v2` 延后等待条件，1×1 交换链仍仅建链。
- `dd3ebae`（1×1 离屏 D3D11 帧边界 `Present()`）：在 `SwapChainProxy::init()` 锁外为 `mode=sync` 与 `mode=streamline`（排除 `ffx_fg`）创建 1×1 隐藏窗口 `DISCARD` BitBlt 占位 D3D11 交换链（`BufferCount=1`、`Scaling=DXGI_SCALING_STRETCH`、`AlphaMode=DXGI_ALPHA_MODE_IGNORE`、`Flags=0`，不调用 `ShowWindow` 与 `slUpgradeInterface`，失败 fail-open），每帧 `Signal(v1)` 后、`Flush()` 前调用一次非阻塞 `Present(0, DXGI_PRESENT_DO_NOT_WAIT)`，补齐驱动重命名池回收所需的 D3D11 帧边界。致命错误立即停用；析构先于 D3D11 设备释放交换链、锁外按同线程销毁窗口，退出路径仅 `Detach`。

**验证结果（E1 + E2）**

- **E1**：Release 构建零错误零警告，`DllMain` 归属 `Dx11FsrBridge.cpp.obj`，`D3D12ProxyFrameLatencyTest`（`120 checks, 0 failures`）与六道 NGX 门禁（含 `ctest` 29/29）全部通过。
- **E2（代理单测 `mode=sync`，`fg=0`、`RTSS=0`、`ReShade=0`、`Reflex=0`）**：频繁传送后真实主窗口恢复 `152.15 FPS`（153 Hz 刷新率），`CResource::Map` 阻塞 `4,679.9 ms → 17.50 ms`（`>300 µs`: `2,145 → 4`），`Unlock` `31,959 → 0`，共享上下文 NV 包 `17.63 → 4.52/帧`，驱动工作线程 CPU `79.13% → <7.51%`。
- **E2（`mode=streamline` DLSS-G 2× + Reflex + ReShade + RTSS 全开，零丢包 ETW）**：频繁传送后按 `HWND` 分离双交换链，真实主窗口 `152.38 FPS`（基础 `76.15 FPS`），1×1 占位窗口 `76.15 FPS`；`CResource::Map` 阻塞 `6,323.5 ms → 7.59 ms`（`>300 µs`: `2,173 → 0`），`Unlock` `0`，`AdapterAllocation/Start` `75`（退化期 `1,120–2,732`），`GetDeviceState` `144,886 → 1,861`，共享上下文 NV 包 `5.51/帧`，驱动工作线程最高 CPU `32.11%`；日志 `d3d12_proxy_d11_boundary_sc ok=1 mode=discard_1x1 streamline=1 reshade_wrap=1`、`first_present hr=0` 且无 `occluded` / `disabled` / 围栏等待失败。用户主观确认频繁传送与转视角无掉帧或卡顿。注：`reshade_wrap=1` 确认 ReShade 以 COM wrapper 包裹了 1×1 占位链，本次实机未见异常。

**后续浮窗/监测软件问题与第 1 步（仅建链）验证（2026-12-31）**　每帧调用占位 `Present()` 后，部分环境反馈监测软件低帧异常或浮窗 FPS 跳动；按单变量隔离将占位链创建与调用解耦，在 `Dx11FsrBridge/D3D12SwapChainProxy.cpp` 新增编译期宏 `DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY`（默认 `1`，无新增 INI 键）：仅创建并持有 1×1 隐藏窗口 `DISCARD` 占位交换链，跳过全部占位 `Present()`（`present_d11_frame_boundary_locked()` 为空操作），保留建链、释放、围栏与 `Flush()` 顺序不变。实测（`policy=create_only`、`streamline=1`、`reshade_wrap=1`、0 `first_present`）：启动日志确认仅建链、全 ETL 仅主窗口 `0x1B0EBC` 有 `Present` 事件（`1,634` 次 / `10.66s` = `153.19 Hz`，`1% Low = 71.1 fps`，占位窗口 `0` 事件），`CResource::Map` 阻塞 `0.689 ms`（`>300 µs = 0`）、`Unlock = 0`、`AdapterAllocation = 6`、共享上下文 NV 包 `2.50/帧`、`dxg_wait = 0.0 ms`，基础帧率 `76.55 FPS`（2× 输出 153 Hz），零丢包且无 `occluded` / `disabled` / 围栏等待失败；用户确认监测软件读数恢复正常。该路径已列为当前首选部署（编译期宏切回 `0` 可恢复每帧 `Present()`），第 2–5 步（`first_ok` / 每 16 帧 / 调间隔 / `Flush1`）暂不继续。

**剩余待验项**

- 2027-01-01 短时前台复测（RTX 4070 SUPER，4K 输出，2×）中，DLSS-G 4K DLAA 延后等待时按实例帧计数折算约 125.6 FPS，立即等待时约 132.7 FPS，浮窗均值 133 FPS。XeFG CUDA（1080p 输入）按连续 180 帧状态日志间隔折算，v3.1.0 约 182.9–183.0 FPS，`2715021` 约 186.5–186.7 FPS。两端均正常退出。折算值假设每个真实帧对应两帧输出，未逐帧测量实际呈现。DLSS-G 对照窗口含菜单操作，XeFG 跨版本对照包含其他改动，等待时机的独立收益仍待复测。
- 长时间切后台（如 10 分钟）→ 切回 → 传送的长时回归（`NOT VERIFIED`）。
- `FbFrameGenBackend=xefg` 回归：确认无 `ngx_dlssg background_suspend`，允许代理输出 `streamline_bg`（`NOT VERIFIED`）。
- `ffx_fg` 路径当前有意未纳入 1×1 占位 `Present()`；若后续在 FFX FG 下观测到同类 D3D11 驱动池退化再单独评估。
- 若仅建链（`create_only`）在更长时间重度传送游玩后仍复发旧 `Map` 长阻塞退化，再按序评估第 2 步 `first_ok`（每链仅允许一次精确 `S_OK` 的占位 `Present()`）。

**相关代码位置**　`Dx11FsrBridge/D3D12SwapChainProxy.h`（`StreamlineHooks::on_background`、`decide_sync_post_wait`、`notify_midframe_before_upscale_dispatch`）、`Dx11FsrBridge/D3D12SwapChainProxy.cpp`（`SwapChainProxy::m_streamline_bg`、`m_last_streamline_present_ms`、`present_sync`、`destroy`、`create_d11_frame_boundary_swapchain_unlocked`、`present_d11_frame_boundary_locked`、`DX11FSRBRIDGE_D11_BOUNDARY_CREATE_ONLY`）、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`cb.streamline.on_background`）、`Dx11FsrBridge/D3D12ProxyFrameLatencyTest.cpp`、`Dx11FsrBridge/NgxDlssG.h` / `Dx11FsrBridge/NgxDlssG.cpp`（`set_mfg_config`、`set_background_suspended`、`suspend_common`、`dlssg_submission_allowed`、`on_swapchain_created`、`on_present_pre`、`on_present_post`、`on_render_submit_start`、`detach_on_process_exit`、`shutdown`）。

---

## 48. 输入边界诊断探针：场景归属、异常记录上限与退出安全待验证

**现状（E1）**　诊断侧车的自动模式 `Enable=1` 仍在启动时抓取，`MaxEvents` 只限制已启动的包。限额为 1 时，连续 6 次不安全互操作拒绝或一个在途包加 5 次忙丢弃均可产生 6 份元数据。手动模式 `Enable=manual` 只允许一次请求，要求独占新目录；轮询及焦点切换可能漏采。DLL 分离后不再依赖普通退出回调排空，子进程测试不替代真实进程退出。

**软件渲染下的校准待验证**　托管 CI 使用 Microsoft Basic Render Driver 时，普通和手动两个 D3D11On12 强制移除设备的子进程均在写完成功标记后以 `0xC0000005` 异常退出。本机显式选用 WARP 时两者均退出 `0`，未复现异常。软件渲染测试暂缺强制设备移除覆盖。需在托管环境复测通用 D3D11 用例并核对 `[SKIPPED]` 摘要，隔离运行两个子进程并采集异常调用栈，再决定何时恢复软件渲染下的强制移除用例。见 `Dx11FsrBridge/ResearchCaptureTest.cpp` 的 `run_child_device_removed`、`test_child_lifecycle` 和 `.github/workflows/compile-check.yml` 的诊断测试步骤。

**实机边界（E2）**　4K DLAA、HDR10、NGX D3D11 直接路径下，自动模式首两笔可按代次、实例低位、帧号、reset、输入和输出资源对上成功派发，但帧号均为 1 且早于首次记录的 FG 开启和后续实例切换。手动模式已完成三局前台单次采集与正常进程退出验证：均产出唯一一组 A/B 同调用派发收据（`dsv_bound=false`，选源前后颜色、深度、运动各自逐字节一致），退出阶段无 `device_removed` 或 `DXGI_ERROR`。同帧溯源与实时 DSV 深度平面读回已证实：桥传给后端的深度纹理在帧内 `CopyResource` 冻结后本帧再无同步，但其后仍有 `dwm=ALL` 绘制写入实时场景 DSV（含前向不透明与半透明+描边成对绘制），后续 MV 绘制全部 `blend_enable=false` 且测试实时 DSV（故 `st==133` 内分数 `B` 像素非 OM 混合），且上采样前 `ClearDSV` 仅含 `STENCIL` 位（`clear_flags=2`）。在最新 `1280×720` ROI 实测中，实时 DSV 模板平面全为 `0`，但浮点深度平面共有 `16,548` 像素严格更近（`100%` `live_z > froz_z`，reverse-Z）：其中 `st==128 & B==65535` 有 `14,026 / 14,034`（`99.94%`）保留前景深度，`st==133` 有 `2,324` 像素自遮挡更近（`295` 个分数 `B` 像素深度不变），另有 `210` 个 `B==0` 边缘/描边像素深度更近。实时 DSV 模板已被清零，而冻结深度保留了不透明阶段模板平面（`128/129/133/137`）。在后续高速镜头运动（约 `153.7 px/帧`）第 2 帧采集（`1920×1080` ROI）中，再次复现 3 次半透明描边颜色绘制无对应 MV 绘制（`773 px` 中 `714/773` 即 `92.4%` 携带背景 MV，与背景运动中位差 `0.0074 px`）。多场景（水面、粒子、UI）安全性、分数 `B` 语义与透明槽仍未验证；另有 `backend_name=ngx` 与 `selected_version=ffx/FSR4`、`pq_chain_active=false` 并存，而 NGX 自身报告 PQ 线性链已启用；派发前 FFX 状态不能代替 NGX 生效参数。

**影响**　首批自动样本可能来自加载期，按帧号单独配对会合并不同事件。自动模式持续拒绝时可能反复写元数据，复用目录可能覆盖旧样本。手动模式只有等待日志、无终态文件时，无法区分未触发、后续无收割入口和写入失败；不得由此推断不存在目标 draw。未编译诊断模块的生产路径不受影响。

**推进需要什么**　针对选源前已存在的 `B` 通道覆盖与部分写入差异补做同帧上游绘制/计算/拷贝/清屏溯源（含 RTV/DSV/混合/模板/描边 VS 标记），以及镜头转动条件下的描边核查。独立核对跨进程目录竞争和过期裁决与渲染领取的并发边界，测试超时阈值应与配置同源。另评估自动模式拒绝记录的总上限和无文件时可观测性，不通过增加抓取量规避。

**相关代码位置**　`Dx11FsrBridge/Dx11FsrBridge.cpp`（`initialize`、`try_fb_upscale_draw`），`Dx11FsrBridge/ResearchCapture.cpp`（`manual_poll`、`DrawCapture`、`submit_manual`、`observe_pre_selection_impl`），`Dx11FsrBridge/ResearchCaptureTest.cpp`（`test_manual_logic`、`test_manual_failures`、`run_manual_detach`），`Dx11FsrBridge/FfxBackend.cpp`（`selected_version_name`、`pq_chain_active`、`create_flags_hex`）。需分别标明派发前观测值和实际后端状态的来源及生效时刻。退出路径核对桥的 `final_shutdown`、`DllMain` 与探针的 `detach_on_process_exit`、`shutdown`。

---

## 49. DLSS-G：间隔重置附近出现同帧重复设置不同常量的错误（E1 已修复，E2 待补命中样本）

**现状（E1 + E2）**　此前在 4K DLAA、HDR10、原生 DLSS-G 2× 日志中，两次 `streamline_gap_reset`（7282 ms、1031 ms）后紧邻 Streamline 报错 `Setting different 'common' constants multiple times within the same frame is NOT allowed!`。现已在本地提交 3 批时空一致性修复并完成 E1 全量验证（`NgxH4ConsistencyTest --strict-h4` 达 `145 checks, 0 failures`、`strict_defect_failures=0`，G1–G6 与等行数对抗变异全绿）：

- **同帧常量/reset 秩序（`bed08e7`）**：通过 `try_begin_constants_send` 与 `gap_reset` 决策表约束同帧常量提交与 reset 顺序；保留活动 frame token 时显式置 `forced_off`，防止 `on_upscale_submit` 与 `on_present_post` 将该帧误判为有效 3D 帧。
- **原生 DLSS-G HUDLess 本帧新鲜度（`36852d5`）**：通过 `InputBankFlipper::can_use_hudless_for_frame` 统一原生 DLSS-G 与 XeFG 的新鲜度判据，在 `g_pre_overlay_mutex` 锁内读取 `g_hudless_ready_this_frame` 消除内联绕过，并在 `om_guard.save_and_unbind` 失败早退前调用 `invalidate_hudless_cache()`。
- **同尺寸切换相机单帧 FG reset（`52ed6e7`）**：通过 `CameraHistoryTracker::switched_from_prev` 与 `TemporalResetReason::CameraSwitch` 在同尺寸 `camera_id` 切换首帧触发单帧 `sc.reset` 与单位重投影阵。

**实机 E2 边界（2027-01-02，4K DLAA、原生 DLSS-G 2×、`NgxLogLevel=3`）**　`11,268` 次派发（`camera_calls=11268`、`render_calls=11268`、`native_faults=0`）、`14` 次 `background_suspend` 切换、`31` 条 `presented=2` 状态行、`0` 次 `Setting different 'common' constants multiple times` / `set_constants_failed` / `ngx_dlssg disabled` / `device_removed` / `DXGI_ERROR` / `crash`，`sl_shutdown_before_exit res=0`，用户目视正常；`temporal_reset` 共打印 `8` 条（`1` 条 `first` + `7` 条 `discontinuity`），未触发第 64 次周期日志，未见 `camera_switch` 抖动风暴。

**仍未验证（保持本条开启）**　① 本局 `streamline_gap_reset` 命中 `0` 次（未出现未伴随 `background_suspend` 的前台 `>1000 ms` 停顿），故该分支的实机触发仍为 `NOT VERIFIED`；② `reason=camera_switch` 因共用 `n <= 8 || n % 64 == 0` 限频配额被启动及切后台 `discontinuity` 占满而未单独打印，单帧切镜日志实证仍为 `NOT VERIFIED`；③ `om_guard` 失败失效分支属异常路径，仅由 E1 覆盖。

**推进需要什么**　在出现 `streamline_gap_reset`（前台卡顿/长加载）的实机日志中确认不再伴随 `Setting different 'common' constants multiple times`；如需直接观测 `reason=camera_switch`，可在独立测试中避开前 8 条限频或按需检查单独配额。

**相关代码位置**　`Dx11FsrBridge/D3D12SwapChainProxy.cpp`（`streamline_gap_reset`）、`Dx11FsrBridge/NgxDlssG.h`（`InputBankFlipper::can_use_hudless_for_frame`、`CameraHistoryTracker::switched_from_prev`、`TemporalResetReason::CameraSwitch`、`TemporalResetTracker::evaluate`）、`Dx11FsrBridge/NgxDlssG.cpp`（`try_begin_constants_send`、`on_upscale_submit`、`on_post_dispatch_pre_overlay`、`on_gap_reset_pre`、`on_present_pre`、`suspend_common`）、`Dx11FsrBridge/NgxH4ConsistencyTest.cpp`。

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

**推进需要什么**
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

**推进需要什么**
1. 等待报告者补充复现时的游戏内画质设置（特效质量、场景细节、动态模糊、泛光）与 `FbTransparentJitter=1` 对照结果。
2. 若在紫色裂隙透明球形折射波扫过草地瞬间能够稳定复现，抓帧核验 `Color.A`（是否打开 `cb0[104].x`）、`Motion.A > 0.25` 及 G-buffer `RTV 6` 是否被该球体改写；否则差异可能源于原生 FSR 2 与 DLSS/FSR 3.1.6 的移动邻域裁剪策略不同。

**相关代码位置**　`Dx11FsrBridge/Dx11FsrBridge.cpp`（`fixed_slot_identify`、诊断采集块、shader dump 钩子）、`Dx11FsrBridge/FfxBackend.cpp`、`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/Ngx12Backend.cpp`、`Dx11FsrBridge/ResearchCapture.{h,cpp}`、`Dx11FsrBridge/ResearchFrameTrace.{h,cpp}`、`Dx11FsrBridge/ResearchShaderDump.{h,cpp}`。

---

## 已解决

### `g_hdr` / `set_hdr` 死状态清理（原 §38 第一组，2026-12-05）

**解决提交**：《refactor(ngx): 删除 g_hdr/set_hdr 死状态，同步副作用账本与行数基线》（`git log --oneline --grep="删除 g_hdr/set_hdr 死状态"` 可定位）

**结论**：删除只写不读的全局 `g_hdr`（声明 + 两处回写）与零调用的 `set_hdr(bool)` 旧接口（声明 + 定义）。`g_hdr` 全仓零读取、`set_hdr(bool)` 全仓零调用（grep 事实），删除不产生任何可观察行为变化。

**级联同步**：副作用账本 50 → 49 条（删去钉 `g_hdr` 回写次数的 1 条）；`NgxBackend.cpp` 行数基线 6873 → 6867（两处：`NgxDecisionsTest.cpp` 的 `kBackendLines` 与 `NgxShapeGuardTest.cpp` 的 `kFiles[0]`，交叉校验相等）；`--help` 的账本条数串改为内部自洽（原「A-6 19 条 = 48 条」在 HEAD 即已过期 —— 实测 A-6×21 条、总数 50 条；现 A-1×2 + A-3×3 + A-4×12 + A-5×11 + A-6×21 = 49）；相关注释原位改写/标注，消除悬空指代。

**验证（E1）**：六道门全绿（形状守卫 19/0、形状守卫自证 0 失败、账本 203 例 0 失败、决策自证 120/0、参数映射 3771/0、ctest 8/8）；中间负例：删后 `g_hdr` 回写探针归零，账本 A-1#3 条目 expected=2 actual=0 变红，其余 49 条绿且顺序未倒退。

**验证（E2，实机，2026-12-06）**：以 `NgxHdr=0`（强制 SDR）启动实机，桥加载成功（`Dx11FsrBridge active`、`hooked D3D11CreateDevice`、交换链 3840x2160），NGX 后端初始化与特征创建全部成功。关键判定行 `ngx_core hdr_flag=0 src=ngx_hdr(0) ffx12_hdr=0 src_kind=forced-off color_fmt=0` 与 `ngx_hdr_decision is_hdr=0 src=forced-off mode=0 sw_fmt=24 color_fmt=23 depth_inv=1 flags=0xA`：`hdr_flag` / `src` / `ffx12_hdr` 三者同源且一致（`flags` 无 IsHDR 位），`ngx_core create_feature ok=1 preset=0 rc=0x1`。与改动前同配置那次运行逐行比对，上述 NGX 判定行**除时间戳外逐字节相同**；两版日志归一化后的消息形状集合差异仅 4 条（均为 `fsr2_on_demand_lowres` 的纹理尺寸变体与 `ffx12_single_instance_passthrough` 分支），**无新增 error / warn / crash 形状**。连续运行 90 s 以上无 `crash` / `device_removed` / `DXGI_ERROR` 标记，画面正常。

### 参数袋读侧的「回读覆盖」由形状守卫覆盖（原 §39 第二件，2026-12-05）

**解决提交**：《test(ngx): create_feature 写入点增加回读覆盖判据》（`git log --oneline --grep="create_feature 写入点增加回读覆盖判据"` 可定位）

**结论**：`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `check_t16` 新增腿 i（回读覆盖）：
从 `NgxBackend.cpp` 的 `diag_check_create_params` 函数体区间解析出「已回读」的参数表项集合
（`get_typed<ngxguard::kParamXxx>`），`create_feature` 的 13 个写入点每一个都必须
「在回读集合里」或「在新增的 `kReadBackExempt` 表里写明为什么不回读」，否则变红。
实测：**回读 5 处 / 写入点 13 处 / 豁免 8 条**。另配两条正对照（回读集合 < 3 处即红；
回读项必须对得上某个 `typed:` 写入点）与两条反向核对（豁免表里的 token 必须真的出现在
写入点里；**豁免行不得指向已经被回读的表项**），防止「作用域读空反而更容易全绿」「豁免表
腐烂后留着死条目」与「豁免表给已回读的表项发一张永久的不回读许可证」。
`--selfcheck` 增一条变异 N43（把第一对回读成对改成 `kParamReset`），只让这一条判据变红；
`kCheckCount` 不变（仍 19 条判据）。N44 是后来补的第二条负例（见下「后续补齐」末条）。

**后续补齐**（2026-12-05，对照审核实测出的两个洞，另补一条负例）：《test(ngx): 回读覆盖判据补「豁免∩回读」并把
回读正则与 T-15 同源》（`git log --oneline --grep="豁免∩回读"` 可定位）
- ① 补「**豁免 ∩ 回读 = ∅**」判定。原判定的短路是「没被回读才看豁免」，于是给一个**已被回读**的
  表项补一条豁免今天全绿，此后**把那处回读删掉也仍然绿** —— 这条豁免成了一张永久的「不回读
  许可证」。现在只要豁免表里的 token 去掉前缀后落在回读集合里就红，报文直接要求删掉该豁免。
- ② 回读解析的正则改成与 T-15 的 `get_typed_re` **逐字同源**（可选 `ngxguard::` 前缀 + 要求
  `(` + 首实参 + 逗号）。旧正则写死前缀、且不要求后面跟着调用，两侧都偏：写死前缀 ⇒ 换个写法
  就**假红**（报文还误导成「代码没回读」）；不要求调用形状 ⇒ 任意文本提及都算**假绿**。
- 两条都不改判据条数（`kCheckCount` 仍 19）；裸名派生提成一处共用（正/反两向同一份）。
- ③ 补一条专属负例 N44（2026-12-05，对照审核指出「新判定没有专属负例」这个判断有误）：
  `--selfcheck` 的变异集**只能**改 `kFiles[]` 里那 10 个被扫描的源文件，改不了测试自己的
  `kReadBackExempt` 表 —— 但这条判定**不需要**动测试自己的表：只改 `NgxBackend.cpp` 里
  `diag_check_create_params` 的 PerfQualityValue 那一对回读（`get_typed<kParamPerfQualityValue>`
  + 紧跟的观测宏）成对换成 `kParamSubrectWidth` / 它的表项宏，`kParamSubrectWidth` 就同时
  「在豁免表里」且「已被回读」⇒ 触发「豁免 ∩ 回读」；`kParamPerfQualityValue` 失去回读 ⇒ 同时
  触发「漏项」，两条报文都落在 T-16 内。**必须成对改**：只改模板实参会让观测宏与表项宏不一致，
  T-15 的语义通道连带变红。实测掩码只有 T-16（`kMutationCount` 43 → 44）。
  落地提交：《test(ngx): 为「豁免∩回读」判定补专属负例 N44 并订正注释》
  （`git log --oneline --grep="专属负例 N44"` 可定位）；同一提交订正了 T-16 里 `continue` 的注释理由 ——
  原注释「再判回读只会多出一条误导性报文」不成立（新判定要求 token 在 `site_set` 里，与该分支互斥）。

**已知边界**（如实记录，不夸大）：
- 本腿只保证「每个写入点都有回读或被明确豁免」，**不保证**回读的期望值来源正确（拿到哪个值、
  与谁比），也**不保证**新增回读调用在真机不会误报；
- **`kParamCreateFlags` 的 Get 回读未做、也未在真机验证** —— 这是**已知缺口**，不是已解决：
  本腿只是让它显式出现在豁免表里，理由写的是「误报会走 `set_mismatch` ⇒ `g_release_all`，
  代价远大于收益」；`kParamSubrectWidth` / `kParamSubrectHeight` 同理（与 Width/Height 同源同值，
  回读 Width/Height 已覆盖同源风险）；
- 4 个 `tex:` 写入点与 `call:apply_render_preset` 是**整体豁免**：`tex` 无法用 `get_typed` 回读
  （`Getter<tex>` 不存在，Get 侧出参是 `void **`），`apply_render_preset` 一次调用写 6 个 preset 键；
- **调用形状的字符串字面量仍会被算作「已回读」**：剥注释器（`strip_comments`）保留字符串内容，
  所以把 `get_typed<ngxguard::kParamXxx>(g_params, ...)` 写进函数体内的字符串字面量里也会被计入
  回读集合。2026-12-05 的收紧只是把它从「任意文本提及」变成「必须是调用形状」，**没有根除**；
  要根除得让剥注释器同时抹掉字符串内容，那会动到所有判据共用的基础设施，不在该批范围。
- 豁免理由的语义正确性无法机械验证，只能人复核（与 T-16 既有的 6 条写入点豁免同性质）；
  2026-12-05 补的「豁免 ∩ 回读 = ∅」只挡住「已回读却仍登记豁免」，挡不住「豁免理由本身写错」。

**为什么先做判据、不直接加回读**：新增真实回读会改变 `set_mismatch` 的触发面（误报即整局放手），
必须实机验证；本条只把「该不该回读」变成必须做的决定，不改任何运行时行为。

### 生成侧 `CreateFeatureInputKey` 的字段清单改由形状守卫覆盖（原 §39 第一件，2026-12-05）

**解决提交**：《test(ngx): key 字段集互校由三处扩到六处并钉住填值点来源》（`git log --oneline --grep="key 字段集互校由三处扩到六处"` 可定位）

**结论**：`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `check_t6` 从「三处字段集合互校」扩到**六处**：
结构体声明 / 比较链 / 单测扰动表 / 填值点 `make_feature_input_key_from` / `key_fail` 日志实参 /
`key_retry` 日志实参，六者两两互校且都必须等于字段数基线（10）。填值点另钉两条来源锚：
`perf_quality` 必须来自 `resolve_create_quality`、`is_hdr` 必须取 `ev.is_hdr`。`--selfcheck` 增一条变异
（填值点把 `k.is_hdr` 改名成结构体里没有的名字），只让这一条判据变红。

**已知边界**（如实记录，不夸大）：
- 只覆盖「字段是否被赋值 / 是否被打印」，**不覆盖其余 8 个字段的取值来源对错**（把 `k.render_w` 填成常量 0 仍全绿）；
- 填值点里同一字段被赋值两次不会红：判据取的是集合，会去重；
- 这是文本判据，不是编译期保证。

### 零拷贝三条 D3D 副作用入账（原 §40，2026-12-05）

**解决提交**：《fix(ngx): 零拷贝三条 D3D 副作用入账》（`git log --oneline --grep="零拷贝三条 D3D 副作用入账"` 可定位；含空格，引号不能省）

**结论**：
- `kSideEffects` 44 → **48** 条：颜色方向的「守卫 + `CopyResource`」、输出方向的「守卫 + `save_and_unbind`」、
  输出方向回写的「守卫 + `{`」与「语句本身」共 4 条，各 `count=1`、`criteria=E-2`；
- 4 条 `--selfcheck` 变异（守卫取反 / 恒真化 / 回写守卫取反 / 回写实参互换）各自「恰好红这一条」；
  `--selfcheck` 的 checks 由 92 增至 **108**。

**为什么是三条不是两条**：原条目只列了颜色方向的 `CopyResource` 与输出方向的 `save_and_unbind` 两处。
计划审核实测发现输出方向的整纹理回写（`if (!inst.zc_out_ok)` 守卫 + `CopyResource`）同样未入账 ——
补完前两处后把该守卫取反 / 恒真化，46 条账本仍全绿 ⇒ 一并入账。

**已知边界**（都是实测出来的，不是推测）：
- `count=1` 是「恰好等于」，将来别处出现同样两行文本会误红；
- **第三处（输出方向回写）的守卫与语句分两条钉**（因为两者之间隔着 5 行，含 `#if` 诊断块与计时行；拼整块会把诊断宏一起钉死）：把 `ctx->CopyResource(in.output_target, inst.output.Get());` 整行**挪到守卫块之外**（行数不变）**所有判据仍绿**。前两处不受影响（语句是守卫的下一行，两行整块，挪走即整块消失）。这属于第 26 节已登记的「非首次出现的语句搬移不覆盖」同一类限制 —— 账本按子串匹配，钉不住「归属关系」；要堵只能加按括号深度的结构判据（属第 26 节的方法学缺口，不在本条范围）。守卫的**取反 / 恒真化**与语句的**实参互换**都已被 A-6-M9 / M10 抓住。
- `#if` 诊断分支的同类调用（`dispatch_step_inputs` 的 `:6369-6384`，基线 `b4072fa`）仍未入账，本次只钉 release 分支。

### 发布构建 Present 钩子策略定案与 `TransparentJitterHook` 帧号回退修复（原 §9，2026-12-04）

**解决提交**：《fix(bridge): 明确发布构建不装 Present 钩子，补 TransparentJitterHook 帧号回退与 present 日志闸门》（`git log --oneline --grep=TransparentJitterHook` 可定位）

**结论**：
- **产品决策定案**：发布构建**按设计不默认安装 `Present` 钩子**（保持零 Present 热路径开销；异步交叠已在下帧 `dispatch()` 内收帧完成），Present 钩子路径功能（`present_probe` / `fsr2_runtime_status` / `tone_map_hdr_backbuffer_to_sdr` / `final_scene_probe`）明确归属诊断构建按需启用（已在 `swapchain_present_hook_needed()` 注释注明）。
- **修两处遗留缺口**：
  1. `Dx11FsrBridge/TransparentJitterHook.cpp`：`frame_provider` 返回 `0`（发布构建 `g_state.frame_index` 恒 0）时与 `provider == nullptr` 同样回退至 `g_calls` 调用计数，消除 `last_frame` 恒为假 `0`；`TransparentJitterHookTest.cpp` 补单测锁定该语义（71/71 通过）。
  2. `Dx11FsrBridge/Dx11FsrBridge.cpp`（`hooked_present`）：`present frame=` 补计数闸门（`frame_index <= 4 || (frame_index % 1024u) == 0`），消除诊断构建开启 Present 钩子时每帧构造字符串并写 INFO 日志（曾 4 分钟产出 35,102 条 / 2.78 MB）。
- **验证**：三套构型零错误重编并通过全量单测（`ctest` 3/3 + 8/8 + `TransparentJitterHookTest` 71/71 + `FbFamilyTakeoverTest`）。

### 长期未定案路线问题归档关闭（原 §1，2026-12-04）

**关闭提交**：《docs(open-issues): 归档关闭原 §1 长期未定案路线问题》（`git log --oneline --grep=归档关闭原` 可定位）

**结论**：用户裁决直接关闭，不再投入：
- **DX11 FSR2 导出层路线**：现行 `FbBackend`（native/ngx）主路线已稳定，不再推进 DX11 FSR2 导出层。
- **OptiScaler `Dx11wDx12` 帧生成闪退**：已知现象对应 `FbBackend=native` + FFX FG 输入路径；`FbBackend=ngx` + `FGInput=Upscaler` + `FGOutput=DLSSG` + HDR10 已于 2026-11-12 实测数万帧无崩溃，原 FFX 路径闪退不再跟进。


### 代码注释悬空编号清理与 `NgxBackend.cpp` 行号自引用锚点化（原 §2，2026-11-14 / 2026-12-04）

**解决提交**：《docs(ngx): 将 NgxBackend.cpp 内漂移的本文件行号自引用改为函数与常量名锚点》（`git log --oneline --grep=行号自引用` 可定位）；前半段悬空编号清理已于 2026-11-14/15 完成。

**结论**：
- **悬空编号清理（2026-11-14/15）**：清理 `NgxBackend.cpp` / `Dx11FsrBridge.cpp` / `NgxBackend.h` 共 27 处旧版 AGENTS 章节引用与未定义审查编号，并在 `NgxBackend.cpp` 文件头为 `SDS` / `T-n` / `E0`–`E3` / `D-n` 补全就地图例（`docs/SDS_NgxBackend.md` 留归档分支不入库，就地图例为永久解法）。
- **本文件行号自引用锚点化（2026-12-04）**：将 `Dx11FsrBridge/NgxBackend.cpp` 中全部指向本文件自身的 16 处行号自引用（13 处裸 `:NNNN` + 2 处 `NgxInstance:269*` + 1 处 `655-659 行`）统一改为「函数名 + 常量名 / 字段名」稳定锚点（保留上游头与跨文件引用如 `nvsdk_ngx_defs.h:169`、`d3d11.h:8523`、`FfxBackend.cpp:*`、`SDS :231`）。
- **验证**：纯注释零逻辑改动 —— 剥掉全部注释后逐行比对 `NgxBackend.cpp` 非注释代码行与改前 100% 一致（`3,482 / 3,482` 行、`NON_COMMENT_DIFFS=0`）；三套构型零错误重编并通过全部单测，三套产物 DLL 大小与改前逐字节一致（`748,032 B` / `920,576 B` / `670,720 B`）。

### FbUpscale 后端独立 depth 提取与 motion 解码拆分常数缓冲（原 §16，2026-12-04）

**解决提交**：《fix(ffx12): 独立 depth 提取拆出专属 depth_cb，消除与 motion_cb 共用 b0 隐患》（`git log --oneline --grep=depth_cb` 可定位）

**结论**：在 `Dx11FsrBridge/FfxBackend.cpp` 的 `InstanceRes` 中新增独立 16 B 常数缓冲 `depth_cb`（由 `ensure_pool` 创建、`release_instance_res` 释放），退回两次派发的 depth 提取段（`!merged_done && depth_ready`）改写并绑定 `r.depth_cb`（缓存 `cb_uploaded_depth`），`r.motion_cb` 专供独立 motion 解码（缓存 `cb_uploaded_flip`），与 `r.merged_cb` 三者彻底隔离。

- **E1 离线实测**（真卡 AMD Radeon RX 9070 XT `0x1002`，D3D11 硬件设备，直接 `#include "FbShaderSource.h"`）：
  - `D3DReflect` 确认 `DepthParams: g_depth_scale@0`、`MotionParams: g_flip@0`、`MergedParams: g_depth_scale@0 g_flip@4`；
  - 旧单缓冲语义（6 组参数 × 3 帧）：`PASS=8 FAIL=10`，全部 `depth_scale != flip` 用例在第 2/3 帧深度 100% 像素错值；
  - 新双缓冲语义：**`PASS=18 FAIL=0`**，全部 6 组（含 `1/-1`、`2/1`、`0.5/-1`、`1/0`、`3/-1` 及 `1×1`/`17×13`/`33×19`）× 3 帧的 depth / mv / reactive 与合并派发逐位一致。
- **构建与 E2 回归**：三套构型零错误重编并通过全部单测；RX 9070 XT 实机发布构建回归约 3.7 分钟 / 6 个实例 / `46,080` 帧，0 `[ERROR]`，画面无异常。
- **未验证边界**：`ffx12::set_motion_flip()` / `set_depth_scale()` 当前全仓仍无调用者且生产默认走合并派发，故 `depth_scale != flip` 的独立两次派发路径由真卡 E1 探针覆盖，实机仅覆盖常规建池与实例切换回归。

### Draw 路径的 PS 门控新 shader 首见延迟（原 §11，2026-12-04）

**解决提交**：《perf(drawhook): PS 门控新增 64 槽无锁已见环形表与 first_sight 观测》（`git log --oneline --grep=first_sight` 可定位）

**结论**：在 `Dx11FsrBridge/PerfProbe.h` 的 PS 门控段新增 64 槽无锁「已见未知 PS」环形表（`k_ps_gate_seen_slots = 64`、`g_ps_gate_seen_keys`、`g_ps_gate_seen_cursor`）与 `first_sight` 区间计数（写入 `perf_probe_funnel_draw` 漏斗行）。白名单命中路径不触碰该表；白名单未命中且不在已见环形表内的未知 PS 立即记录并**无条件放行一次**（`first_sight = true, canary = false`），二次及以后再按 `stride=64` 抽样/拒绝。

- 选用 64 槽（512 B）而非 8 槽：单帧 `element_count == 3` 的全屏绘制约 ~38 次，8 槽会在每帧非目标后处理 PS 间互相驱逐导致抖动；64 槽可容纳整帧工作集且按 `min(cursor, 64)` 截断扫描上限。
- 统计计数 `g_ps_gate_first_sight` 门控在 `DX11FSRBRIDGE_ENABLE_DIAGNOSTICS` 下，无诊断发布构建零额外计数原子操作。
- **验证**：三套构型（Release NGX ON / Diagnostics+Tests / Release NGX OFF）零错误重编，Release `.map` 确证含 `g_ps_gate_seen_cursor` / `g_ps_gate_seen_keys`；`PerfProbeTest` 839/839 全过（含首帧学习不计 `via_canary`、64 槽无抖动、第 65 个 key 绕回驱逐与漏斗行 `first_sight=` 输出；自开销 `ps_gate_hit=0.44 ns`、`ps_gate_reject=4.35 ns`）；RX 9070 XT 实机发布构建回归约 3.3 分钟 / `44,032+` 帧，0 `[ERROR]`，画面无异常。
- **未验证边界**：本次实机为无诊断发布构建，`perf_probe_funnel_draw` 里的现场 `first_sight=` / `via_canary=` 分布尚未在诊断构建下采样采集。

### NGX 参数袋（`NVSDK_NGX_Parameter` 虚表）厂商调用补 SEH 守卫（2026-11-24）

**解决提交**：`b87c859`《fix(bridge): NGX 参数袋的厂商虚表调用补 SEH 保护》

**结论**：新增 `Dx11FsrBridge/NgxParamGuard.h`，提供 9 个 POD-only 的 `inline __declspec(noinline)` 包装
（4 类 `Set`：u32/i32/f32/纹理；4 类 `Get`：u32/i32/f32/void*；外加 1 个 DLSS 最优设置回调包装），
46 处调用改走包装（31 个 `Set`、14 个 `Get`、1 处回调）。
「9 个包装」是**定义数**（`kGuardWrapperCount`）；链进产物的只有 **8 个** —— `get_f32` 的唯一调用点
在 `if (sharpness_out != nullptr)` 内，而它的唯一调用方传 `nullptr`，整块被编译器消除（**不是**漏了一个）。
命中后置**进程级粘滞位**，并让 `should_release_all()` 返回真 ⇒ 降级到原生上采样，
而不是让访问违例带走整个游戏进程。

**证据**

- E1（独立探针）：三种坏 vtable 形态（全槽 `0x10`）在**有无 `/EHsc` 两种构型**下均被接住，
  异常码 `0xC0000005`，进程存活；正对照不进 `__except`。
- 产物确证：8 个实际链进产物的包装在 `.pdata` 全部带 `EHANDLER`，处理器 RVA 指向
  `__C_specific_handler` ⇒ `__try` 确实编进了二进制，不只是「编译通过」。
- E2（真实会话）：约 100 秒 / 6244 帧的一局里 `ngx_vt_guard armed wrappers=9` **恰好一条**、
  `trip`/`state` **各 0 条**；其余功能标记（`init ok=1`、`create_feature ok=1`、
  `release_all`=0、`set_mismatch`=0）与改动前逐项一致。

**成本（`dispatch` 路径）**

- 生产头实测净增 **+1.31 ns/次**。
- `dispatch` 内受守卫的厂商调用是 **16 次** = 11 处无条件 `Set` + 1 处受 `g_dt_enabled`（默认 true）
  守卫 + 4 处无条件 `set_tex`；`NgxUseReactiveMask=1` 时再加 1 处，**上限 17 次**。
- ⇒ 每次 `dispatch` 约 **21 ns** —— **不是每帧**：`dispatch` 同帧可被多次调用。
  按 60 fps 帧预算计占 **0.00013%**、按 240 fps 计占 0.0005%
  ⇒ **任何游戏内 A/B 帧数对比都会落在噪声里**，测出「无差异」只证明「测不出来」。
- 故验收改用无量纲比值 `(C0−A0)/A0 < 1.0`：实测 min 口径 **+0.91**、median 口径 **+0.66**，
  属边界通过（20 次独立运行中 3 次越过 1.0；原因是基线 A0 用的是「立刻返回」的桩，仅 1.4 ns，
  而真实 NGX `Get`/`Set` 要做哈希查找，远贵于此 ⇒ 实机相对开销远小于此比值）。
- ⚠️ **不要引用早期原型的 `+28.0%`**：那是 `__try` 内联在循环体里的形态，与生产的 `noinline`
  包装差约 3.6 倍（原型 +0.345 ns vs 生产 +1.31 ns）。

**其余调用点的执行频率（已确认，仍然成立）**

- `query_dlss_optimal_range` 的 12 处虚调 + 1 处回调按 **display 尺寸缓存**，每个尺寸只跑一次。
- `apply_render_preset` 的 6 处受 `g_render_preset`（默认 0）守卫 ⇒ 默认配置下一次都不执行。
- `set_tex` 的 **9 个调用点**（`create_feature` 4 + `dispatch` 5）另经定义体内那 1 处包装受益，
  所以「按调用点数」会得到 54 —— **46 是受守卫的厂商调用数，不是调用点数**。

**已知边界（设计取舍，不是缺陷）**

- 粘滞位**不可恢复**：一次瞬时的厂商异常会让本局**永久**退回原生上采样，直到重启游戏。
  与既有的 `g_release_all` 语义一致；恢复条件需要实机证据才能判定，本次不做。
  ⚠️ 将来若要加恢复能力，应给粘滞位**单独**加条件，**不要**去动不可逆的 `g_release_all`。
- 守卫的 `__except` 过滤器在 C++ EH **之前**运行 ⇒ 厂商抛出的 C++ 异常（异常码 `0xE06D7363`）
  也会被接住，与访问冲突走同一条降级路径。**改动前更糟**：Release 未启用 `/EHsc`，
  这类异常无人接 ⇒ `terminate` ⇒ 进程消失。方向是改善，但这是**真实的语义变化**，必须记录。
  目前没有任何证据表明 NGX 依赖「异常能传到调用方」做流程控制（仅代码阅读，未实证）。
- 日志里 `ex=0xE06D7363` 与 `ex=0xC0000005` 必须**分开呈现**：前者可能是厂商正常的参数校验，
  后者是厂商真的踩了非法内存，处置优先级不同。

**相关代码位置**

- `Dx11FsrBridge/NgxParamGuard.h`：9 个包装与粘滞位本体
- `Dx11FsrBridge/NgxBackend.cpp`：46 处受守卫调用点（`ensure_init` 1 / `query_dlss_optimal_range` 12+1 /
  `apply_render_preset` 6 / `create_feature` 8 / `diag_check_create_params` 5 / `dispatch` 12）、
  `set_tex` 定义体内的 1 处、`should_release_all()`

### issue #19「NVNGX 启动即静默退出」（2026-11-23）

**解决提交**：`970c5e0`《fix(bridge): 修正 k_idx_set_hdr_metadata 槽号（39 → 40）》、`87de7f6`《fix(bridge): 交换链等对象的 vtable 克隆长度改按原表实际长度》、`ecc12f7`《fix(bridge): vtable 长度探测先验证槽位可读再解引用》、`12841a5`《fix(bridge): 交换链原函数改为按原 vtable 登记，消除跨类尾调》。

**结论**：报告者实测确认崩溃消失（两个交换链类各 `registered=7`，未出现 `swapchain_original_vtable_unavailable`）。**未在报告者机器上复现**；根因由「独立探针复现同类崩溃 + 现场寄存器与返回地址逐项一致」得出。

**两个独立缺陷（按报告者命中的顺序）**

1. 克隆长度按公开接口项数（`IDXGISwapChain4` = 41）而不是原表实际长度。实测（Windows 11 26300 / RTX 4070 SUPER）交换链原表有 242 个连续代码槽；克隆用 `VirtualAlloc` 提交整页并清零 ⇒ 41 之后全是 0；DXGI 在引用计数归零时读其中一个深层槽（该机 `dxgi.dll` 10.0.26100.9818 上是槽 44）⇒ `RIP=0`。
   独立探针验证（只加载 `d3d11.dll`，无游戏、无 OptiScaler、探针自身不装钩）：克隆 41 槽 → 崩溃（`ExceptionCode 0xC0000005`、`ExceptionAddress 0x0`、`RBP=0x0000000100000001`、`[rsp]=dxgi.dll+0x3A23B`）；克隆 64 / 128 槽 → 存活。
2. 七个「原函数」指针是**全局单例**，第一个交换链类填满后不再更新 ⇒ 第二个类把自己的 `this` 传进第一个类的函数体，按错的对象头布局读 `[this+8]`（实测该值为 0）⇒ 在 `dxgi.dll` 内空读。改为按原 vtable 登记后消失。

**已证伪的说法（不要重新提出）**

- 「0 字节 `Dx11FsrBridge.log` ⇒ 崩在日志器初始化之前 ⇒ 与 NGX 无关」。实测 `BridgeLogger` 只在 writer 线程关闭文件时 flush，`std::ofstream` 缓冲约 4090 字节 ⇒ 0 字节日志只说明「崩在日志器初始化之后、累计不足约 4 KB 之前」，**不定位**崩溃点。该日志已改为定期 flush（`36d3ea4`），此判据此后不再成立。
- 「短 vtable 已被排除」：当时只核了 OptiScaler 是否实现满 41 个槽，没核 41 这个数本身对不对。

**未验证**

- 崩溃未在报告者机器上复现；上面第 1 条的「槽 44」是维护者机器上 `dxgi.dll` 的读数，换一个 `dxgi.dll` 版本偏移会变。
- 报告者在 `fix19c`（`12841a5`）上 draw 钩子一次都没触发，在 `fix19d`（相对前者只多 67 行日志、0 行删除）上 DLSS 正常介入。两者代码只差日志 ⇒ **不能记为代码修复**，也未解释；最可能是该采集窗口内没有经过被挂钩槽位的 draw。`fix19d` 日志里三条 `vtable_clone_result what=context … action=installed` 的 `requested_slots=149` / `detected_slots=302` / `patches=12` 与实现一致。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `clone_and_patch_vtable`、`cloned_vtable_capacity`、`k_idx_set_hdr_metadata`、七个 `g_original_*_by_vtable` 表。

### 随包 OptiScaler 在启动期缺线程 TLS 槽导致崩溃（issue #20 `not planned` 关闭，绕过方案 `StreamlineSpoofing=false`，2026-11-23）

**解决提交**：`f334ce7`《docs(open-issues): OptiScaler TLS 崩溃条目改为已关闭状态》

**结论**：**无修复**。崩溃点在第三方二进制内部，本仓库没有可执行的修复动作，issue 已以 `not planned` 关闭。用户侧唯一可用的是**绕过**（`StreamlineSpoofing=false`，可选再加一份本地二进制补丁），本仓库不发布该补丁。以下技术结论保留，供下一个遇到同样崩溃的人检索，也作为报上游的起点。

- 崩溃形态：2.5.0、Windows 11 Insider、RTX 3080，启用 OptiScaler 后启动即 `0xc0000005`；事件日志故障模块 `OptiScaler.dll`、模块内偏移 `0x3e87a`。该 DLL 的 SHA-256 与发布包内那份**逐字节相同** ⇒ 不是被替换或改过的版本。
- 该偏移的指令是 `48 8B 04 C8`（`mov rax, [rax+rcx*8]`），按 `gs:[0x58]` 索引线程 TLS 数组 ⇒ 崩在 **`gs:[0x58]` 自身为空**，即该线程没有 TLS 数组；**不是**「索引越界」。同一 DLL 的静态 TLS 模板 `+0x14` 初值是 `0x80000000`，不是 `-2`（报告者实验里把 `-2` 写进去，那是合成值）。两个 TLS 回调的 RVA 为 `0x3349FC` / `0x335074`。
- 报告者用以临时启动的 35 字节原地补丁落在指令边界上（`0x3E866..0x3E888`，收在 `jle` 末尾）。**本仓库不发布**上游二进制的十六进制补丁：组件链靠上游官方 SHA-256 锁定与校验，打补丁会让校验链失效，且每次上游发版都要重算地址。
- **悬空的判别项（不得当成已确认）**：曾向报告者提出「只把 `StreamlineSpoofing` 设为 `false`、不打补丁，是否足够」，**始终未获答复**。这一条决定 TLS 路径是唯一触发点还是两个触发点之一，关闭时仍未答。
- **「桥注入导致 TLS 缺失」不是结论**，也不能反过来当成「已排除」：桥的两条加载路线都是 `LoadLibrary`，桥先于 OptiScaler 载入，并会在每个模块加载完成时改写其 `LoadLibrary*` / `GetProcAddress` 导入表 —— 但**没有任何证据**把这件事与缺 TLS 槽联系起来。
- 继续下推需报给上游 OptiScaler 仓库，并附上面三项证据（指令语义、静态 TLS 模板 `+0x14` 初值、两个回调 RVA）；Windows 11 Insider（Build 29704）是否相关仍未确认，若上游需要应补一个稳定版 Windows 的对照。

**相关代码位置**：触发点不在本仓库代码内。桥侧只有注入与导入表改写（`Dx11FsrBridge/Dx11FsrBridge.cpp` 的模块加载钩子）。

### 本游戏退出路径不执行 `DllMain(DLL_PROCESS_DETACH)` 与 CRT `atexit`（平台事实，会话统计已改为运行期心跳，2026-11-23）

**解决提交**：`fbf650e`《fix(bridge): 透明队列抖动的会话汇总改为运行期输出（每 30 秒）》（缓解）。本条**不是可修的缺陷**，是必须遵守的平台事实。

**结论**：进程结束时 `DllMain(DLL_PROCESS_DETACH)` 与 CRT `atexit` 处理器**都不执行**（实测 2026-11-23，一局约 1 分 34 秒）。已按此事实改掉唯一依赖退出路径的功能：会话统计改为运行期低频输出（`transparent_jitter_stats periodic=1 period_s=30`），不再依赖退出路径。

- **判据**（任一命中即说明 DETACH 期代码跑过）：日志里出现**不含 `periodic=` 的** `transparent_jitter_stats` 行、`[SHUTDOWN]`、`uninstall_hooks`、`blog_shutdown`。**26 份历史日志里这几项各 0 命中**，而每一份都有安装期行。
  ⚠️ **必须排除 `periodic=1` 的行**：该前缀另有**运行期心跳**输出（字段 `period_s` / `calls_total` / `overridden_total` / `saw_*_sticky` / `has_obs` / `last_value` / `dispatch_total`，每 30 秒一次）。心跳与退出路径无关，把它当判据会得到**必然为真**的假阳性。
- 同一局的侧车诊断 trace 也停在安装期，`DETACH` 阶段一行都没有；同时**没有**错误通道记录 ⇒ 是「没执行」，不是「执行了但写入失败」。启动器日志里没有结束游戏/终止进程的记录，也没有崩溃记录 ⇒ 是**游戏自己在退出时终止进程**，这是带自我保护的游戏面对注入型 DLL 时的常见做法。
- **影响**：**任何放在 DETACH / `atexit` 里的代码在本游戏上等于死代码**，包括 `transparent_jitter::shutdown()` 的会话汇总行、`DetourDetach` 的钩子摘除（「卸载钩子」这条路径从未被执行 ⇒ 任何依赖它的推断都不成立）、`blog::shutdown()` 的收尾（日志结尾不是它刷出来的，而是靠周期性 flush）。⇒ **不能用「退出时打一行汇总」作为任何功能的观测手段**。
- **配套的三条结构性事实**（原登记在上游退出卡死条目里，与本事实同源，只在此处保留）：OptiScaler `dllmain.cpp` 的 `DLL_PROCESS_DETACH` 里所有 hook 卸载被注释（注释说明 "causing issues during shutdown"）；`CreateThread(getGpuInfo)` 句柄丢弃、无法等待；`isShuttingDown` 只是标志，没有真正的线程 join。
- **例外（不要当成永远不执行）**：有过一次记录到 DETACH 期的运行 ⇒ 排查任何「退出时没生效」的问题时，**必须先确认这次退出到底走没走到 DETACH**，不能假设。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `DllMain` 的 `DLL_PROCESS_DETACH` 分支、`hooked_present`、运行期心跳的发射点；`Dx11FsrBridge/TransparentJitterHook.cpp` 的 `shutdown()`；`Dx11FsrBridge/BridgeLogger.cpp` 的 `blog::shutdown()`。

### 焦点日志块按后端分流，ngx 下不再把未使用的 AMD SDK 当成「这局在用什么」（2026-11-14 修，2026-11-29 收口）

**解决提交**：`f945231`《fix(ngx): 焦点块在 ngx 后端下不再报 FFX 信息》、`1a9df8f`《diag(ngx): init 行补 entry= 字段，标明谁提供 CreateFeature 入口》、`987e43d`《fix(ngx): 更正焦点块修复里的三处错误论断与一处锁存缺陷》。

**结论**：已修；native / ngx（注册表 NGX）/ ngx（外部实现）三种组合都实机确认过块的内容。

- **缺陷原状比条目描述的更严重**：不是「缺摘要」，是「有摘要，但内容是错的」。`backend=ngx` 的会话里焦点块照常打印三行，报的却是 AMD 的 FFX SDK 与 `FSR?` —— `ffx12::dispatch()` 在 ngx 模式下同样返回 true（分流后走 `ngx::dispatch`），而块里取的 SDK 路径与 `matched_version_name()` 在 ngx 下从未被赋值 ⇒ 两行都是默认值。读日志的人会据此认定「这局在跑 FSR」，方向正好相反。
- **四处改动**：
  ① 焦点块加 `BACKEND :` 行（`native` / `ngx`；`FbBackend=auto` 时带 `auto=… vendor=…` 落位摘要），排在 `GPU :` 之后；取 `ffx12::backend()` 的真值而非 ini 字面量 —— `auto` 时 ini 里写的是 `auto`，实际落位由型号决定。
  ② `SDK :` → `FFX SDK :`、`FSR :` → `FFX :`；ngx 模式下两行标注 `(unused, backend=ngx)`，不再把未使用的 AMD SDK 与 `FSR?` 当成「这局在用什么」。两处改名与 `BACKEND :` 行**无条件生效**，故 native 也从三行变四行。
  ③ `ngx_core init ok=1` 行追加 `dlss=` / `source=` / `provider=` / `entry=`：`source` 取 `loaded` / `file` / `none`，用来区分「本进程已装载的模块」与「特征目录里的候选文件」；`dlss=` 取**已加载模块**的 FileVersion，模块未加载才退回特征目录里的文件，取不到打 `dlss=?` 而不省略字段（行格式要稳定，便于脚本比对）；`entry=` 是真正被绑上十个 `NVSDK_NGX_D3D11_*` 导出的模块路径，与「从哪条路找来的」`provider=` 是两个不同事实 —— 装外部实现时 `provider=` 常指向它自己，而真正提供入口的是另一份模块。版本与 entry 只在首次初始化成功时读一次、写一次。
  ④ `Dx11FsrBridge/CMakeLists.txt` 链 `version` 库；用直接链接而非 `GetProcAddress`（少一条运行期失败路径，依赖在加载期暴露）。
- **原条目「DLSS 版本没有任何一行」不完全成立**：`ngx_log_cb` 透传的 `[NGXSecureLoadFeature] … nvngx_dlss.dll version: 310.9.16` 就是版本行，但它受 `NgxLogLevel>0` 与回调内 200 条硬限流约束，`NgxLogLevel=0` 时整条消失 ⇒ 需要一个不依赖日志等级、行格式稳定的自有字段。
- **⚠️ 如实记录的风险面**：`version.dll` **不是** KnownDLL（本机实测 KnownDLLs 共 38 项、无 VERSION）⇒ 这条 import 走标准 DLL 搜索顺序，**游戏 exe 目录优先于 System32**。这与仓库既有的 `user32` / `d3d11` / `dxgi` 属同一类风险面，不是本改动新引入的类别。
- **锁存缺陷（`987e43d` 修）**：版本读取原先「先置标志再读」，首次读失败会把 `dlss=?` 永久锁存；现改为**取到非空才锁存**。另：该行的版本字段在**首次初始化成功的那一局**内不可观测（代码在 `g_inited = true` 之后，而 `ensure_init` 首行即 `if (g_inited) return`，退避窗口只用于失败的 init），只有 `shutdown_all()` 之后重建才重读。

**实机验证**

- **2026-11-14，两次真实 ngx 会话（注册表 NGX）**：焦点块四行一致 —— `GPU : …` / `BACKEND : ngx` / `FFX SDK : (unused, backend=ngx)` / `FFX : (unused, backend=ngx)`；`ngx_core init ok=1 available=1 rc=0x1 dlss=310.9.16 source=loaded provider=nvidia_registry`。零回归：`create_feature ok=1` 各一次、`DISPATCH_FAILED` 零次。`source=loaded` 有独立价值：它证明版本取自本进程**已装载**的模块，而不是特征目录里的候选文件 —— 两条路可能给出同一版本号，只看数值无法区分。
- **2026-11-29，native 模式（本条原先唯一未验证项）**：`FbBackend=native` 一局，块输出四行、无 `(unused…)` 标注：

  ```
    GPU : NVIDIA GeForce RTX 4070 SUPER (vendor=0x10DE)
    BACKEND : native
    FFX SDK : …\payload\AMD\amd_fidelityfx_upscaler_dx12.dll
    FFX : FSR3.1.5  [OK]
  ```

  `DISPATCH_OK` 18 行、`DISPATCH_FAILED` 0 行；块只出现一次（首帧派发成功的一次性闸门）。
- **2026-11-29，ngx + 外部实现（外部实现冒充 `_nvngx.dll` 提供入口）**：`BACKEND : ngx` 与两行 `(unused, backend=ngx)` 同形；`init ok=1 … dlss=310.9.16 source=loaded provider=nvngx_load entry=…\OptiScaler\OptiScaler.dll`；`DISPATCH_OK` 8 行、`DISPATCH_FAILED` 0 行。这一局顺带证明 `provider=` 与 `entry=` 确实是两个事实：走的是裸名装载（`provider=nvngx_load module=_nvngx.dll`），真正提供入口的是另一份模块。

**未做与理由（定案，不是漏做）**

- 读 `OptiScaler.ini` 的 `[Upscalers] Dx11Upscaler` 不做：现成读取器 `unsafe_dx11_on12_backend_selected()` 返回 bool 不是值，要改签名；且它读的是游戏 exe 目录的 ini，仓库里只有模板，真实运行目录那份由谁写入、何时写入未核实；它报的也只是「配置意图」不是事实。
- 块在桥未接管时打 `state=SKIP` 不做：已有 `ngx_core backend=`、`fsr2_translation_blocked` 等信号，新增块的收益不抵噪声。
- 独立 NGX 摘要块不做：把 `BACKEND :` 与 DLSS 版本并入现有行已覆盖主要痛点，独立块与焦点块内容重复。
- `hit.path` 不持久化：只保留有消费者的 `kind`，不引入没有读者的状态。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `log_focus_block()` 与两个调用点、`record_adapter_info()`；`Dx11FsrBridge/NgxBackend.cpp` 的 `ngx_core init` 行、DLSS 版本读取与锁存、`ProviderHit`、`try_external()` / `scan_loaded_modules()`、`resolve_feature_dirs()`；`Dx11FsrBridge/CMakeLists.txt`。

### DLSS 选档的实机验收：9/9 非默认精度全部创建成功（2026-11-13 测，2026-11-29 收口）

**解决提交**：`5f37dd6`《feat(ngx): DLSS 档位改用 NGX 合法区间查询，失败按输入 key 重试》、`a37c965`《fix(ngx): ratio > 3.0 的渲染精度改选 UltraPerformance》。

**结论**：机制已实现并验收 —— 本机 9 个非默认渲染精度全部 `create_feature ok=1`（9/9）。
设计与取舍（为什么不用 `AllocateParameters`、为什么不释放 `g_params`、三个调用点为何必须同源）见
《DLSS 选档改由 NGX 区间查询决定（2026-11-13）》，本条目只留**验收数据与边界**。

**验收判据**：`pq_range` 六行 → `pq_select mode=… picked=N` → `pq=N` → `create_feature ok=1`，四者逐条对账；
对照 0.999 在 `b632cc5` 之前的旧行为是 `ok=0 rc=0xBAD00010`。

**实机验证一（2026-11-13 21:51，N 卡 + 驱动自带 NGX，3840x2160，渲染精度 0.999）**

```
pq_range pq=0 name=MaxPerf          dw=3840 dh=2160 opt=1920x1080 min=1920x1080 max=3840x2160 tol=60x33
pq_range pq=1 name=Balanced         dw=3840 dh=2160 opt=2227x1253 min=1920x1080 max=3840x2160 tol=60x33
pq_range pq=2 name=MaxQuality       dw=3840 dh=2160 opt=2560x1440 min=1920x1080 max=3840x2160 tol=60x33
pq_range pq=3 name=UltraPerformance dw=3840 dh=2160 opt=1280x720  min=1280x720  max=1280x720  tol=20x11
pq_range pq=5 name=DLAA             dw=3840 dh=2160 opt=3840x2160 min=3802x2138 max=3840x2160 tol=60x33

pq_select mode=interval picked=5 picked_name=DLAA pq=5 pq_name=DLAA r=3836x2156 d=3840x2160 tol=60x33 ranges_ok=5
create_feature ok=1 preset=0 rc=0x1
```

- 查询路径生效：`mode=interval`，无 `mode=ratio` / `query_unavailable` / `shared_singleton`
  ⇒ 独立参数对象可用，「宁可不查也不污染 `g_params`」这条防线未被触发。
- **0.999（ratio 1.001）由区间查询选中 `DLAA` 并 `ok=1`**，而不是靠 `perf_quality_for_create`
  把 UltraQuality 硬改成 MaxQuality ⇒ 治本路径在本例有效。
- **`ranges_ok=5` 而非 6**：这一局的 provider 没有返回 `pq=4`（UltraQuality）的区间行 ⇒
  「六档全查到」不是普遍情况（对照：2026-11-29 的外部实现返回 6 档，见验证二）。
  `pick_quality_from_ranges` 只在已查到的档里挑，不影响正确性，但回退路径要能容忍部分档缺失。
- **容差是分档的，不是统一值**：`pq=0/1/2/5` 是 `60x33`（`3840/64`、`2160/64`），
  而 `pq=3` 是 `20x11`（它的上限只有 1280x720）。与 `range_upper_tolerance(upper)=upper/64` 一致，
  也说明原文「约 2 像素」不成立。

**全档位实机核对（本机 3840x2160 + 驱动自带 NGX，两次会话）**

9 个非默认渲染精度全部走过，`create_feature ok=1` 9/9，零失败。
其中 0.2~0.9 在 2026-11-13 23:12–23:21 两次会话内测得；0.999 来自同日 21:51 的另一次会话（该会话只有这一个精度）。

| 精度 | render | ratio | mode | 选中 | 结果 | 会话 |
|---|---|---|---|---|---|---|
| 0.2 | 768x432 | 5.00 | `ratio` | UltraPerformance | `ok=1` | 23:13 |
| 0.3 | 1152x648 | 3.33 | `ratio` | UltraPerformance | `ok=1` | 23:13 |
| 0.4 | 1536x864 | 2.50 | `ratio` | UltraPerformance | `ok=1` | 23:13 |
| 0.5 | 1920x1080 | 2.00 | `interval` | MaxPerf | `ok=1` | 23:20 |
| 0.6 | 2304x1296 | 1.67 | `interval` | Balanced | `ok=1` | 23:20 |
| 0.7 | 2688x1512 | 1.43 | `interval` | MaxQuality | `ok=1` | 23:21 |
| 0.8 | 3072x1728 | 1.25 | `interval` | MaxQuality | `ok=1` | 23:21 |
| 0.9 | 3456x1944 | 1.11 | `interval` | MaxQuality | `ok=1` | 23:21 |
| 0.999 | 3836x2156 | 1.001 | `interval` | DLAA | `ok=1` | 21:51 |

- **分界线在 ratio 2.0**：`≤ 2.0` 走 `interval`（render 落在某档区间内），`> 2.0` 走 `ratio` 回退（`reason=no_interval`）。
  回退路径已实测可用，不是纸上设计。注：`> 2.0` 的两个具体成因不同 —— 0.2/0.3 低于所有档位的 `min`；
  0.4（1536x864）则是**高于** `pq=3` 的 `max+tol`（1300x731）、又低于其余档位的 `min`（1920x1080），同样落空。
- **0.2 / 0.3 的档位归属**：两者 `ratio > 3.0`，原本落 `quality_from_ratio` 的 `else` ⇒ DLAA（不放大）。
  改成 UltraPerformance 的理由是**语义一致**：3.3x / 5.0x 属于极端降采样，对应最高档的 UltraPerformance，
  而 DLAA 是「不放大」的档位。这是一次判据对齐，**不是画质改善**（画质优劣未做 A/B 量化对比）。
  `ratio ≤ 1.0`（原分辨率 / 超采样）仍返回 DLAA，两个分支刻意分开。
- ★ **一条被证伪的推断**：此前认为「实际倍率超出档位名义能力时 NGX 会拒绝」（0.2 需 5x、0.3 需 3.3x，
  而 UltraPerformance 名义 3x）。实测两者均 `ok=1` ⇒ NGX 未拒绝。证据只有这两个尺寸，
  不要据此断言 NGX 对所有尺寸都放宽。

**实机验证二（2026-11-29，`NgxProvider=external` 反向对照，外部实现充当 NGX provider）**

```
ngx_core provider_mode=external
ngx_core provider pick mode=external registry=- external=1 decision=use_external
ngx_core provider resolved=nvngx_load module=_nvngx.dll
ngx_core init ok=1 available=1 rc=0x1 dlss=310.9.16 source=loaded provider=nvngx_load entry=…\OptiScaler\OptiScaler.dll
ngx_core pq_query_params ok=1
pq_select mode=interval picked=0 picked_name=MaxPerf pq=0 pq_name=MaxPerf r=1920x1080 d=3840x2160 tol=60x33 ranges_ok=6
create_feature ok=1 preset=0 rc=0x1
```

- **外部实现返回的是独立参数对象**（`pq_query_params ok=1`）⇒「共享单例」这条防线**没有被触发**。
  日志里 `shared_singleton` 0 条、`mode=ratio` 0 条。
- **同一显示尺寸下区间数值随 provider 变化**，`ranges_ok` 也从 5 变 6（下表）。这是「档位不是比例」的又一条一手证据：
  判据必须问运行时，不能写死一张比例表。
- **零回归**：`create_feature ok=1`、`DISPATCH_OK` 8 / `DISPATCH_FAILED` 0、`set_mismatch` 0。
  该局 render=1920x1080（ratio 2.00）落在 `pq=0` 区间内 ⇒ 选 MaxPerf，与全档位表中 0.5 那一行一致。

| 档位 | 驱动自带 NGX（2026-11-13） | 外部实现（2026-11-29） |
|---|---|---|
| `pq=0` MaxPerf | opt=1920x1080 min=1920x1080 max=3840x2160 tol=60x33 | 同左 |
| `pq=1` Balanced | opt=2227x1253 min=1920x1080 max=3840x2160 tol=60x33 | opt=2258x1270 min=1920x1080 max=3840x2160 tol=60x33 |
| `pq=2` MaxQuality | opt=2560x1440 min=1920x1080 max=3840x2160 tol=60x33 | 同左 |
| `pq=3` UltraPerformance | opt=1280x720 min=1280x720 max=1280x720 tol=20x11 | opt=1280x720 min=1280x720 max=3840x2160 tol=60x33 |
| `pq=4` UltraQuality | 无区间行 | opt=2953x1661 min=1920x1080 max=3840x2160 tol=60x33 |
| `pq=5` DLAA | opt=3840x2160 min=3802x2138 max=3840x2160 tol=60x33 | opt=3840x2160 min=3840x2160 max=3840x2160 tol=60x33 |

**诚实边界（不得据此认为已充分验证）**

- 全部数据来自**一台机器、一个 DLSS 版本（310.9.16）、3840x2160 一种显示分辨率**。
- **`shared_singleton` 分支没有实机证据，且本机做不出来**：两条 provider 路线（注册表真 NGX、外部实现）
  都返回独立对象。判据本身是 `ensure_query_params()` 里三行指针比较（`qs == g_params`），可按 E0 阅读；
  它的**下游**（查询失败 ⇒ 选档回退比例表、可用性不降级）已由 2026-11-13 的 `mode=ratio`
  （渲染精度 0.2/0.3/0.4，`reason=no_interval`）实测覆盖。要真正覆到该分支，需要一份
  「同一进程内两次 `GetCapabilityParameters` 返回同一对象」的实现 —— 本机没有，这是**缺条件**，不是没测。
- 「区间可能比 `CreateFeature` 宽松」仍只有间接证据：驱动侧 UltraPerformance 区间是 `min=max=1280x720` 一个点，
  而 0.3/0.4 声明该档仍 `ok=1`；外部实现把它的 `max` 放宽到 `3840x2160`，方向一致但是第二个 provider 的样本，
  仍只覆盖两个尺寸。缓解措施（选「最贴近 optimal」的档而不是「最贴近上限」的档）已实现并有单测。

**相关代码位置**：`Dx11FsrBridge/NgxBackend.cpp` 的 `query_dlss_optimal_range()` / `refresh_optimal_ranges()` /
`ensure_query_params()` / `release_query_params()` / `resolve_create_quality()`；
`Dx11FsrBridge/NgxParamMap.h` 的 `render_range_contains()` / `pick_quality_from_ranges()` / `range_upper_tolerance()`；
`Dx11FsrBridge/NgxParamMapTest.cpp` 第 [10] 节。

### NGX 后端的画面与平台验证（2026-11-13）

**解决提交**：`40a6d8e`《fix(ngx): NgxHdr 默认改为 0，避免 IsHDR 导致的拖影》、`d76a437`《feat(ngx): 新增 D3D11 NGX (DLSS) 超分后端》、`9e1d301`《chore(release): 版本号迭代到 2.5.0》。

**结论**：画面验证已完成，随 2.5.0 发版。

- 画质问题的根因：桥交给 NGX 的是 PQ 码值、不是线性光，`NgxHdr=auto` 在 HDR 会话解析成 HDR（`create_flags=0xB`，含 `IsHDR`），DLSS 按 HDR 管线解释这些码值 ⇒ 角色走动 / 转视角时大面积拖影。默认改为 `0`（`create_flags=0xA`，不置 `IsHDR`）后拖影大幅改善，`auto` 三态保留作逃生舱。三处同步：`load_config` 的兜底、`Dx11FsrBridge.package.ini:203`、`scripts/Deploy-Bridge.ps1:123`。
- 维护者 2026-11-13 确认：鬼影 / 闪烁 / 锐度、HDR 与 SDR 两种会话、非 N 卡平台、多实例均已实测通过，并随 2.5.0 发布。
- 现场自查判据：`ngx_core init ok=1 available=1`、`ngx_core create_feature ok=1`、`ngx_hdr_decision is_hdr=… src=…`。

### 非 NVIDIA 平台借用外部 NGX 实现（2026-11-13）

**解决提交**：`c67daf5`《feat(ngx): 支持从外部实现解析 NGX 入口，非 NVIDIA 平台经 OptiScaler 呈现 DLSS 接口》。

**结论**：机制落地并经实机验证，随 2.5.0 发版。

- `NgxProvider` 三态：`nvidia`（注册表 `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` 的 `FullPath` → `_nvngx.dll`，失败即确定性失败）/ `external`（先 `LoadLibraryW(L"_nvngx.dll")`，OptiScaler 的加载钩子会返回它自己；再枚举已加载模块，找导出 `NVSDK_NGX_D3D11_Init_Ext` 的那个）/ `auto`（先 nvidia，失败再 external）。
- 外部实现失败可重试：5 s 退避 × 12 次 ≈ 60 s，用尽才记 `reason=provider_missing` 并回落 native。
- 画质契约：对方是 OptiScaler 自带的 FSR 2.2.1（D3D11 静态 FFX），**不读** `MV_Scale_X/Y`（按 UV 单位处理运动矢量），`IsHDR` 直接决定它走不走 HDR 分支。注意 `40a6d8e` 的提交说明写过「OptiScaler 会把 IsHDR 改回 1」⇒ 桥把 `NgxHdr` 默认改成 `0` 只覆盖**绕过** OptiScaler 的路径，外部实现路径上的 HDR 判定仍归 OptiScaler 的 ini。
- 取证行：`ngx_core provider_mode=…`（配置要什么）与 `ngx_core provider resolved=… module=…`（实际用了谁，kind ∈ `nvidia_registry` / `nvngx_load` / `loaded_module`）。

### `FbSingleInstance` 缺省 0 + NGX 后端强制单实例（2026-11-13 复核）

**~~旧结论（已证伪）~~**：曾记为「`d76a437` 把缺省由 0 改为 1 是有意修正，保留缺省 1，多实例场景无回归」。

**证伪依据**：`379f343`（2026-09-28）引入时缺省 1，是为绕开当时**全局单份**的 FFX12 GPU 互操作共享层；同日 `f9e52b3` 起该层已改为按 `instance_key` 独占（纹理/UAV/SRV/尺寸池/context/挂起槽全部按实例隔离，只剩 fence 全局），`68ed170`（2026-10-02）因此把缺省改为 0 全量接管，并实测左右 1:1 分屏两路各自 100% 接管（0 拒绝 / 0 吞掉 / 无覆盖层 / 无冻结）。`d76a437` 在合并 NGX 后端时把代码与模板双双改回 1，提交说明写「缺省值与发布 ini 对齐」——改动前两处**本来都是 0**，所谓对齐不成立，属回归。

**现结论**：缺省恢复 0（全量接管），两处同步：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的读取点与 `Dx11FsrBridge.package.ini`；`scripts/Deploy-Bridge.ps1` 不写该键（新增为第四个「故意不写」的例外），缺键时走代码内建缺省 0。FFX 后端多机位场景回到 `68ed170` 的已验证行为。

**NGX 后端不同**：NGX 的 feature 与资源池是**真全局单实例**（`NgxBackend.cpp` 的 `g_inst`，v8 起不再是 map + LRU），只支持一条流水线。全量接管下两路视图交替派发时：尺寸/格式不同 ⇒ 每次 `instance_key` 变化都 `destroy_instance()` + `create_instance()`；尺寸格式全等 ⇒ 走跨 key 复用但每帧复位时域（原注释：否则两个视图的时域累积互相污染）。两种都不可能两路同时正常出图 ⇒ NGX 后端**无视该键**、一律只接管一个实例（`single_instance_takeover_effective()`），日志行 `ngx_core backend=ngx … single_instance=forced` 记录该强制。

**未验证**：NGX 后端多机位场景未实机复测（结论来自代码审计：全局唯一实例 + 逐 key 重建/复位两条路径都不可并发）；FFX 全量接管沿用 `68ed170` 的分屏实测，本次只改缺省值，未重跑。

### `FbBackend=auto` 与 DLSS 运行时（2026-11-13）

**解决提交**：`af3f9ad`《feat(ngx): FbBackend 支持 auto，按显卡型号选择后端》、`42020f2`《feat(installer): 新增「超分输入类型」，只装桥时也补 DLSS 运行时》。

**结论**：安装路径上「auto 在 RTX 上选中 ngx 却没有运行时」已不存在，auto 正向路径实测通过，随 2.5.0 发版。

- 安装器与桥共用一条判据（`srinput::uses_ngx()`：`ngx`，或 `auto` 且判为 RTX），补文件与选后端不再两套口径；落点两处（桥的特征目录 `payload\Bridge\ngx\` 与 OptiScaler 的组件目录），只下一次网。
- 主页新增「超分输入类型」行（界面 Auto / FFX / NVNGX ↔ ini `auto` / `native` / `ngx`），选完立刻写回**已安装**的 `Dx11FsrBridge.ini`；`scripts/Deploy-Bridge.ps1` 仍故意不写该键，保留用户原值。
- 非 RTX 想借外部实现呈现 DLSS 接口时，仍须显式选 NVNGX（写 `FbBackend=ngx`）。
- 仍然成立的一条（**刻意保留，不算缺陷**）：运行时被手工删掉时，ngx 会 `init ok=0` 并逐帧 fail-open 到游戏原生 FSR2，不会自动改走 native —— 避免出现第二套可用性判据（`AGENTS.md` §五.1）。
- 已核对 2.5.0 两个归档（`dist\原神解帧FSR插件包_v2.5.0.7z` 与 `dist\github-release\GenshinFSRBridge_v2.5.0.7z`）里的 `payload/Bridge/Dx11FsrBridge.ini`：`FbBackend=auto`、`NgxHdr=0`、`FbSingleInstance=1`。末项是 2.5.0 自带的缺省回归（见本文《`FbSingleInstance` 缺省 0 + NGX 后端强制单实例》一节）：两处当时确实同为 1，但值本身是错的，本轮已恢复 0。

### `create_feature` 参数性失败按输入 key 重试（2026-11-13）

**解决提交**：`5f37dd6`

**结论**：机制已实现，构建 / 单测 / **实机验证均通过**。

- **实机验证（2026-11-13 22:02–22:03，同一次游戏运行内完成，未重启）**：
  为复现失败，临时加入诊断开关强制走区间查询之前的旧选档（绕过区间查询与
  `UltraQuality`→`MaxQuality` 兜底；该开关验证后已删除，未进入任何提交）。日志时序：
  ```
  22:02:29  pq_select mode=legacy_diag pq=4 UltraQuality r=3072x1728
            create_feature ok=0 rc=0xBAD00010
            key_fail … retry_eligible=1
            family_release reason=create_feature_rc reason_rc=0xBAD00010 cleared=1
  22:02:48  create_feature ok=0 rc=0xBAD00010        ← 精度未变 ⇒ key 相同 ⇒ 未重试
            key_fail … retry_eligible=1              ← 闸门已打，family_release 不再重复
  22:03:13  key_retry … prev_rc=0xBAD00010           ← 精度改为 0.7 ⇒ key 变了
            create_feature ok=1 rc=0x1
            key_retry_result ok=1 prev_rc=0xBAD00010
  ```
  验证到的事实：① 失败被复现；② `retry_eligible=1` 字段确实存在（验收 grep 可用）；
  ③ `family_release` 在失败瞬间解除 family skip 且**只打一次**（无日志洪水）；
  ④ **key 相同不重试**（22:02:48）；⑤ **key 变化才重试并成功**（22:03:13）；
  ⑥ **全程无需重启游戏**。
- 注意：本次是通过诊断开关构造的失败。正常路径下区间查询已能选到合法档位
  （同日 21:51 实测 0.999 精度 `picked=DLAA` → `create_feature ok=1`），
  因此该重试路径在未注入失败的会话中通常不会触发 —— 这是预期行为，不是未生效。

- **判据若失效会长这样**（原按「未验证」登记的三条症状，实测通过后并入本条，供日后排障对照）：
  ① **自愈不生效** —— 有 `key_fail retry_eligible=1` 但**没有** `key_retry` 行 ⇒ 说明 key 判据恒假；
  ② **自愈了但不出图** —— 有 `key_retry_result ok=1` 而 `DISPATCH_OK` 仍为 0；
  ③ **反复重试造成卡顿** —— `key_retry` 的出现频次高于每 2 秒一次（最小重试间隔 2000 ms 失效）。

- 缺陷原状（用户提供的事故日志）：`create_feature ok=0 rc=0xBAD00010` 后，用户把渲染精度
  由 0.999 改回 0.5，日志仍 `DISPATCH_FAILED` 一路失败到结束 —— 只能重启游戏。
- 根因有两层，缺一不可：
  1. `NgxInstance::feature_create_failed` 在对象生命周期内永不清除（`S-81` 的"永久不重试"）。
     ★ `S-81` 是 `NgxBackend.cpp` 注释里的**旧审查编号**，含义就地说明（读者不必去别处找）：
     同一对象生命周期内锁存 `feature_create_failed`，尺寸/格式变化只释放资源、**不重试**；
     锁存只在实例对象销毁时随对象消失。最初的理由是 `CreateFeature` 失败的根因
     （`PathListInfo` 配错，rc=`0xBAD0000B`）**不会自愈**，相同输入重试只会每帧阻塞 + 每帧重复日志。
     ★ 本轮为何放宽：该理由只覆盖"根因不会自愈"这一类，而实机出事的是**参数性**失败
     （rc=`0xBAD00010` `UnsupportedParameter`）—— 玩家把渲染精度改回去，输入就变了，
     本该能建起来。⇒ 保留 S-81 的保守默认（非白名单 rc 仍然不重试、`g_release_all` 照旧置位），
     只对"白名单 rc + 输入 key 确实变化 + 间隔足够"这三个条件同时成立的情形放行一次；
     任何一条不满足都退回 S-81 的原始行为。
  2. 三个置位点都同时置 `g_release_all`，而它是 **0→1 不可逆**的全局放手信号，被
     `Dx11FsrBridge.cpp` 的两道每 draw gate 与 `NgxBackend.cpp` 的一处 gate 读取
     ⇒ 一旦置位，`dispatch` 在**到达**锁存判据之前就返回了。**只清锁存不会生效**，
     这是原待办配方里漏掉的一环。
- 修复（三重窄门，任何一条不满足都回到"不重试"）：
  1. **rc 白名单**：只有 `NVSDK_NGX_Result_FAIL_UnsupportedParameter`（`0xBAD00010`，
     `third_party/ngx/nvsdk_ngx_defs.h:169`）不置 `g_release_all`；其余一切 rc（含未知 rc、
     含 `0xBAD0000B`）维持原样置位 ⇒ 未知新 rc 默认仍是保守放手。
  2. **输入 key 变化**：`ngx_param_map::CreateFeatureInputKey` 记录 render/display 宽高、
     选档结果、`g_render_preset`、create flags、`color_fmt`/`output_fmt`、
     `resolve_is_hdr` 的决策（**不是** `g_hdr`，后者只是回写镜像）。key 相同 ⇒ 仍然不重试。
     比较实现已搬进纯函数层 `ngx_param_map::same_feature_input_key`，由 `NgxParamMapTest`
     第 [11] 节逐字段钉住（每加一个字段必须同时加断言，否则该段会红）。
     ★ `color_fmt`/`output_fmt` 是后补的：原实现漏了它们，反例是后缓冲由 `R10G10B10A2`
     换成 `R16G16B16A16_FLOAT` 而 create flags 不变 ⇒ key 判「相同」⇒ 自愈被漏判。
  3. **最小重试间隔 2000 ms**（`kFeatureCreateRetryMinMs`）：给「连续失败」一个频率上限。
     真实理由是 **DLSS `CreateFeature` 失败时会阻塞**（不是「尺寸逐帧抖动」——key 的 10 个
     字段全是低频事件驱动量，不随帧变化，该说法已证伪并就地标注）。该值**未实机标定**，
     是保守猜测值，不是测量值。
- 另两个置位点（`no_params` / `null_resource`）**不记录 key、不参与重试**：它们是环境性 /
  接线缺陷，与"换一组输入参数"无关；纳入重试会让每帧的建池失败反复重跑 `CreateFeature`。
- 取证行（默认 `NgxLogLevel=1` 即可见，均为 Error 级）：`create_feature key_fail … retry_eligible=1`
  （失败并记下 key）、`create_feature key_retry …`（key 变化、即将重试）、
  `create_feature key_retry_result ok=1 …` 或 `ok=0 … same=1|0 rc_known=1|0`（重试结果；
  `same=1` 说明本次 rc 与上次相同、更像环境性问题）。
  ★ `new_rc` 取的是**本次调用**真实的 rc（`create_feature` 的出参），**不是**
  `feature_fail_rc` —— 后者只在白名单 rc 时才被写，读它会得到上一次的旧值。
  ★ `rc_known=0` + `new_rc=0xFFFFFFFF` 表示本次**没走到 NGX 调用**（`no_params` /
  `null_resource` 两条早退路径），此时 `same=` 无意义、固定为 0。
- 冻帧对照的取证行：`ngx_core family_release reason=create_feature_rc reason_rc=0x… cleared=N`
  —— 白名单失败分支里**只打一次**（进程级 `std::atomic` 闸门）。它出现即证明那行
  `notify_accumulate_result(false, …)` 真的执行过；`cleared=` 是该调用的累计次数（≥1）。
- 热路径影响：key 比较**只在 `feature_create_failed` 为真时**执行 —— 那时 `dispatch`
  本来就要 `return false`；成功路径上仍是一次 bool 判断，与改动前相同。
- 未改动的边界（刻意）：`release_pool_resources` / `create_pool` 仍然不碰锁存
  （否则 `0xBAD0000B` 会每帧重试）；`quality_from_ratio` / `perf_quality_for_create`
  行为未变。

### DLSS 选档改由 NGX 区间查询决定（2026-11-13）

**解决提交**：`5f37dd6`

**结论**：判据已治本（不再假设「档位 = 固定比例」）；构建 / 单测 / **实机验证均通过**。

- 缺陷原状：`quality_from_ratio()` 用手写比例表选档（1.0–1.3 → UltraQuality 等六条），
  而每个档位能接受的 render 尺寸区间由驱动与模型决定、**不是比例**。渲染精度 0.999
  （ratio≈1.0016）因此落进 UltraQuality ⇒ `create_feature ok=0 rc=0xBAD00010`
  （`NVSDK_NGX_Result_FAIL_UnsupportedParameter`，`third_party/ngx/nvsdk_ngx_defs.h:169`）。
  `perf_quality_for_create()`（`b632cc5`）只改结果、不改判据，挡不住下一个档位错配。
- 新判据：`query_dlss_optimal_range()` 照 `nvsdk_ngx_helpers.h:65` 的
  `NGX_DLSS_GET_OPTIMAL_SETTINGS` 重写（不 vendor 那个头 —— 它末尾 include 了仓库里没有的
  `nvsdk_ngx_helpers_d3d.h` / `_cuda.h`）；六档各查一次合法 render 区间，挑包含当前
  render 尺寸的那档，每轴上界留 `max/64` 容差。都不包含或查询失败 ⇒ 回退
  `quality_from_ratio` + `perf_quality_for_create`（= 改动前行为，逐字不变）。
- **参数对象污染的处理（本次最大的风险点）**：区间查询要往参数对象上 `Set` 四项
  （Width/Height/PerfQualityValue/RTXValue）。做法是**另调一次**
  `NVSDK_NGX_D3D11_GetCapabilityParameters()` 拿**独立**对象（`g_query_params`），
  绝不在全局 `g_params` 上查询。为什么不用 `AllocateParameters`：SDK 头文件里
  `NVSDK_NGX_D3D11_AllocateParameters` 的注释说明它分配的表**不预置能力项**
  （该头未入库，随驱动 / SDK 分发），而
  `NGX_DLSS_GET_OPTIMAL_SETTINGS` 自己的注释（`nvsdk_ngx_helpers.h:83-84`）就写着
  「callback 取不到时可能是用了 AllocateParameters，改用 GetCapabilityParameters」。
  若实现返回**同一个指针**（单例 provider），判为查询不可用并回退 —— 宁可不查也不污染。
  释放：`shutdown_all()` 里对本对象调 `NVSDK_NGX_D3D11_DestroyParameters`；
  全局 `g_params` **不释放**（这是既有的设计约定：桥不销毁 NGX 的参数表，
  与 `NgxBackend.cpp` 里「不调 `g_params->Reset()`」是同一条约束）。
- 缓存：区间只依赖 display 尺寸，按 `(dw, dh)` 缓存六档结果；`create_feature` /
  `diag_check_create_params` 本来就不是每帧路径，缓存是额外保证。
- 调用点三处同源（否则 `set_mismatch` 误报）：`create_feature` 的 `Set`、
  `diag_check_create_params` 的回读期望值（该函数整体在 `DX11FSRBRIDGE_ENABLE_DIAGNOSTICS`
  内，生产构型不编译）、`make_feature_input_key_from` 的 key 字段。
- 取证行（Error 级，默认 `NgxLogLevel=1` 可见）：`pq_query_params ok=0|1 reason=…`、
  `pq_range pq=N name=… opt=… min=… max=… tol=…`（每档一条，实际可能少于六条——
  本机就没有返回 UltraQuality 那一档）、
  `pq_select mode=interval picked=… pq=…` 或 `pq_select mode=ratio pq=… reason=…`。
- 与规格的一处出入（如实记录）：容差原文写「1/64（约 2 像素）」，而 `upper/64` 在 1280 上
  是 20 像素、2560 上是 40 像素 ——「约 2 像素」应是估算。实现按**公式**（1/64），
  并把实际 tol 打进日志，单测 [10] 有一条断言专门防止后人按文字改成常量 2。
- **实机验证（2026-11-13 21:51 单精度 + 23:12–23:21 全档位）**：9 个非默认渲染精度
  全部 `create_feature ok=1`。ratio ≤ 2.0（0.5~0.999）走 `interval`，ratio > 2.0
  （0.2~0.4）走 `ratio` 回退（`reason=no_interval`），两条路径都实测可用。
  附带结论：① 本机驱动不返回 UltraQuality 那一档的区间（`ranges_ok=5` 而非 6），
  「六档全查到」不是普遍情况；② 容差是**分档**的（`60x33` vs `pq=3` 的 `20x11`），
  说明原文「约 2 像素」不成立；③ `CreateFeature` 的校验确实比 optimal settings 宽松
  —— `UltraPerformance` 区间是 `min=max=1280x720` 一个点，而 0.3/0.4 声明它仍 `ok=1`。
- `ratio > 3.0`（渲染精度 0.2/0.3）的档位归属同日改过：原落 `else` ⇒ DLAA，
  改为 UltraPerformance 属于判据对齐（倍率语义），**不是画质改善**；
  实测两个精度均 `ok=1`，与改前的画面观感差异很小，未做 A/B 量化对比
  ⇒ 画质优劣未验证。`ratio ≤ 1.0` 仍返回 DLAA，两分支刻意分开。
- **2026-11-29 补测（`NgxProvider=external`，外部实现充当 NGX provider）**：返回 **6 档**（含 `pq=4` UltraQuality）、
  区间数值与驱动自带 NGX 不同 ⇒ 档位是否齐全**取决于 provider**，不是驱动的固定行为；
  该局 `create_feature ok=1`、`DISPATCH_FAILED` 0。接受对照的完整数据见
  《DLSS 选档的实机验收：9/9 非默认精度全部创建成功（2026-11-13 测，2026-11-29 收口）》。
- **覆盖范围有限**：一台机器、一个 DLSS 版本、3840x2160 一种分辨率；两条 provider 路线都返回
  独立参数对象 ⇒ `shared_singleton` 分支仍无实机证据（原因见上述验收条目）。

### 帧生成开启 HDR 时画面发灰（上游 OptiScaler 缺陷，本地补丁绕过并实测通过，2026-11-12）

**解决提交**：`d95e4e1`《docs(open-issues): 记录帧生成 HDR 发灰的上游根因与本地绕过方案》（根因与绕过方案入库；补丁本身改的是 OptiScaler 源码，不在本仓库）

**结论**：已定位为上游 OptiScaler 缺陷，本仓库已用本地补丁绕过并**实机实测通过**。

- **现象**：HDR10 输出 + `FGInput=Upscaler` + `FGOutput=DLSSG`（XeFG 相同）时画面整体发灰、对比度塌陷；把 `FGOutput` 改成 `nofg` 立刻恢复正常。与是否真的开启插帧无关 —— 即使菜单里不启用帧生成，只要 `FGOutput != nofg` 就发灰。
- **根因**：`Dx11wDx12` 互操作路径下真正上屏的是 FG 交换链（`_CopyDx11BackBufferToShared` → `_CopyDx11SharedToDx12FGBackBuffer` → `_fgSwapChain->Present`），但 `_fgSwapChain` 的 HDR 色彩空间**从未被设置**。游戏调用的是 `WrappedIDXGISwapChain4::SetColorSpace1`，它只转发给真实 D3D11 交换链；`Dx11wDx12SC::SetColorSpace1` 虽实现了转发到 `_fgSwapChain` 的逻辑，但实测调用次数为 **0** ⇒ 后缓冲是 PQ 编码、呈现链按 SDR 解释，画面发灰。
- **修复**：在 `Dx11wDx12SC::Present` 首帧把 `State::outputColorSpace`（`WrappedIDXGISwapChain4` 记录的游戏设置值）同步给 `_fgSwapChain`，并加 `_fgColorSpaceSynced` 保证只做一次。补丁 +34 行，改 `dx11_with_dx12_sc.cpp` / `.h` 两个文件。
- **验证**：修复后日志出现 `FG swapchain colour space set to 12`（12 = `DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`），**仅首帧一次**；实机确认不再发灰。对照：官方 nightly-20261106（commit `d6b02459`）原版同样发灰，加此补丁后正常。
- **上游状态**：已检索 OptiScaler 全部 issue（`HDR+swapchain` / `HDR+framegen` / `HDR state:open` / `washed`），无相关报告；上游 master 至今仍是原始实现。
- **维护要点**：构建必须用与已部署依赖匹配的 commit —— 用 master HEAD 会因 59 个提交差异导致 Streamline 初始化崩溃（日志 `Exception detected` + 迷你转储）；项目默认 `PlatformToolset=v143`（VS 2022），只有 VS 18 的环境需改为 `v145`；上游若修复此处，本地补丁即可移除。

### 游戏退出后进程卡死需手动结束（上游 OptiScaler 缺陷，issue #512 未修，本仓库无动作，2026-11-12）

**解决提交**：`02a36b2`《docs(open-issues): 记录游戏退出后进程卡死属上游 OptiScaler 缺陷》

**结论**：上游 OptiScaler 缺陷，本仓库无法从桥侧修复。**已归档，不再投入。**

- **现象**：关闭游戏窗口后 `YuanShen.exe` 残留，占用 4–5 GB 内存，必须任务管理器「结束任务」才能再次启动。每次退出都发生。
- **对照实验**：关闭 OptiScaler 后进程 3 秒内正常退出；开启时残留进程表现为线程数 1、模块数 0、`Stop-Process -Force` 被拒绝（内核已标记 terminating）。
- **根因**：OptiScaler.log 最后一行是 `DLSSG_Common::Deactivate`，之后无输出。该函数（`framegen/dlssg/DLSSG_Common.cpp:32`）以 `queueParallelismMode = eBlockPresentingClientQueue` 调用 `sl::DLSSGSetOptions()`，上游在此处自带注释 `// Potential crash point on exit`。进程退出期间 present 队列已不可用，于是永久阻塞。
- **上游状态**：issue #512（2025-06-09，已关闭）报告了同一现象，维护者回复 "known issue ... Will be eventually fixed"，此后 5 个月无修复。
- **为何不修**：阻塞发生在 OptiScaler 自身的 DLL 卸载路径，桥无法介入。
- **配套的三条结构性事实**（`dllmain.cpp`：`DLL_PROCESS_DETACH` 里 hook 卸载被注释、`getGpuInfo` 线程句柄丢弃、`isShuttingDown` 无 join）与本仓库的退出路径约束同源，已并入本区《本游戏退出路径不执行 `DllMain(DLL_PROCESS_DETACH)` 与 CRT `atexit`》条目，不在此重复。

### 发布管线不启用 NGX 构型（2026-11-10）

**解决提交**：《chore(ngx): NVIDIA NGX 头随仓库分发，发布构型启用 NGX 后端》（`git log --oneline --grep=chore(ngx)` 可定位）。

**结论**：采用与 OptiScaler 相同的做法 —— 把编译所需的 NVIDIA NGX 头随仓库分发，发布包因此带上 NGX 后端。

- `Dx11FsrBridge/third_party/ngx/` 现有固定 commit（`a291cc7` / DLSS 310.7.0）的 `nvsdk_ngx_defs.h`、`nvsdk_ngx_params.h`、许可原文 `NVIDIA-SDK-LICENSE.txt` 与 `NOTICE.md`（含字节数与 SHA-256 表）。
- `tools/Fetch-NgxHeaders.ps1` 由「下载器」变成「下载/校验/升级三用」：`-Verify` 只读本地按固定哈希校验（CI 用它，手改头文件会直接失败），`-Update` 只打印新哈希。
- `build-release.yml` 新增正向断言：打包后按 UTF-16 查 `payload\Bridge\Dx11FsrBridge.dll` 里的 `FbBackend` / `NgxRenderPreset` / `NgxHdr` / `ngx_hdr_decision`，缺任一即让构建失败 —— 以后不可能再静默降级成 NGX OFF。
- 许可文本随包分发：`payload\Bridge\NVIDIA-NGX-SDK-LICENSE.txt`（打包时从 `third_party/ngx/` 复制，缺失即打包失败）。

**残余风险（务必知悉）**：这不是许可合规，只是「先例多、执行风险低」。NVIDIA RTX SDKs License §4.e 禁止使 SDK 受开源许可约束，§2.c 要求以同等保护条款分发，RTX Supplement §1 把授权限定在 NVIDIA GPU 系统；本仓库以 GPL-3.0-or-later 分发含 NGX 代码的二进制因此仍与之冲突，风险落点是编译并分发该二进制的人。

### `third_party/ngx/README.md` 与实际脚本不一致（2026-11-10）

**解决提交**：《chore(ngx): NVIDIA NGX 头随仓库分发，发布构型启用 NGX 后端》（`git log --oneline --grep=chore(ngx)` 可定位）。

按现状重写：只列已入库的 2 个头、说明为何不能 include 第三个（会触发 `__imp_NVSDK_NGX_D3D11_*` 链接失败）、写明 CMake 默认 ON 且**不存在** `DX11FSRBRIDGE_NGX_INCLUDE_DIR` 变量、给出升级 5 步（含刷新 NOTICE 表与许可原文）。

### NGX 第 9 步的 500 ms 等待：代理是否需要它没有任何正向证据（2026-12-02）

**解决提交**：《refactor(ngx): 首次初始化的结算等待改由入口归因决定，并抽成纯层常量》

**结论**：`ensure_init()` 第 9 步在初始化成功后、`CreateFeature` 之前等的那 500 ms，原先按「命中来自哪条发现路径」决定：注册表命中就付。可注册表只说明那条路找到了模块，**不说明谁在回答** —— 代理劫持 `LoadLibraryW` 把 `_nvngx.dll` 换掉之后，代理合成的答案会被当成真 NGX 而白付这笔等待。判据改为由**实际被绑定的入口模块基名**派生的 `proxy`（`0` = 真 NGX / `1` = 代理 / `-1` = 取不到），与同一处的拒绝闸门共用同一次派生；只有 `proxy == 0` 付，`1` 与 `-1` 都不付（`-1` 是「不知道」，把它当真 NGX 等于凭空加一次等待）。等待量抽成纯层函数 `ngx_provider_pick::settle_wait_ms()` 与常量 `kSettleWaitMs`，由单测钉住映射、常量值与返回值非负（返回值要喂 `Sleep`，负值会变成巨大等待），生产侧只剩一处调用；只表示发现路径的 `ProviderHit::nvidia` 字段一并删除，避免被后来者误读成「谁在回答」。本条缺的正是「代理在回答、且不付这 500 ms 也成功」的正向样本 —— 下面两局给出了它。

**验证（E2，实机）**：2026-12-02 连续两局，用同一份构建产物，中途只把启动器插件的 OptiScaler 开关由关改开（跑完已改回）。**代理在回答的一局**：启动器插件日志先证明 OptiScaler 已装进进程（`optiscaler_load_success`），随后桥打印 `ngx_core init ok=1 available=1 rc=0x1 … provider=nvidia_registry entry=…\payload\OptiScaler\OptiScaler.dll`（入口模块基名不是 `_nvngx.dll` ⇒ `proxy = 1`；同局的 `ngx_core feature_req at=preinit … proxy=1` 是逐字记录，不是事后派生）、`ngx_core init_slow first_init_us=1861964.0 sleep_ms=0`，紧接着 `ngx_core create_feature ok=1 preset=0 rc=0x1`，同局无 `ngx_core init refused`、无崩溃/黑屏。**真 NGX 的一局**：`entry=…\_nvngx.dll` ⇒ `proxy = 0`，`ngx_core init_slow first_init_us=4714097.0 sleep_ms=500`、`create_feature ok=1` ⇒ 该付的那支照付，没有误伤。（两局原始日志随后都被同目录轮转覆盖，读数取自当次验收记录；代理那局的独立旁证是启动器插件日志里的 optiscaler_load_success 与当次逐字抄录。）真 NGX 为什么必须付这 500 ms：2026-11-10 实测「不付则 CreateFeature 无效」（代码旁注仍在 ensure_init() 第 9 步）。两局 `init_slow` 各 1 条、都等于同局 `init ok=1` 的条数。旧判据是「注册表命中就付」，所以在 `provider=nvidia_registry` 的局旧构建必定打 500 ⇒ 这行 `sleep_ms=0` 本身即证明新判据在这份产物里生效，不是旧产物重放的假象。

**诚实边界**：插件清单里 OptiScaler 开关的默认值就是开（两个安装脚本无条件写 `1`，只有 ReShade 按显卡策略收敛）⇒ 按仓库默认安装得到的就是代理构型，这条收益走的是**默认路径**；本机这台机器的开关此前被手工关成 `0`，这次为取样本放回默认值、跑完已还原。仍不能据此断言「所有用户都开着」——老包与用户手改都会关掉它。另外 `first_init_us` 的前后差值**不能当判据**：它是墙钟量，跨局极差远大于 500 ms；真正的证据是 `sleep_ms=0` 这个**判据输出值本身**。本批未做帧数测量 —— `sleep_ms` 是一次性初始化等待，不在每帧路径上。

**相关代码位置**：`Dx11FsrBridge/NgxBackend.cpp` 的 `ensure_init()` 第 9 步（`settle_wait_ms(proxy)` 的调用点）与「③ 归因」段的 `proxy` 派生处；`Dx11FsrBridge/NgxProviderPick.h` 的 `settle_wait_ms` 声明与 `kSettleWaitMs` 常量；`Dx11FsrBridge/NgxProviderPick.cpp` 的 `settle_wait_ms()` 函数体；`Dx11FsrBridge/NgxProviderPickTest.cpp` 的 `test_settle_wait_ms()`。

---

### NGX 选档与区间判据搬进纯函数层，兜底改写增加区间否证（2026-12-01）

**解决提交**：《refactor(ngx): 把选档与区间判定搬进纯函数层》、《refactor(ngx): 兜底改写加区间否证，取证行追加 rewrite 字段》、《docs(ngx): 修正兜底改写落地后失实的注释》、《test(ngx): 骨架选档场景补 rewrite 断言》

**结论**：`resolve_create_quality` 的三条出口（`query_unavailable` / `no_interval` / `interval`）判据搬成纯函数 `decide_create_quality`，连同 `quality_from_ratio` / `perf_quality_for_create` / `rewrite_interval_pick` 一起落在 `NgxParamMap` 层，后端只剩薄转发。本条的实质问题得到处理：当 `picked == 4`（UltraQuality）且驱动报告的 MaxQuality 区间确实存在却不包含当前渲染尺寸时**放弃改写**（`pq` 保留 4），因为改写只会换到一个更不覆盖该分辨率的档位；`ranges[2].ok == false` 视为「不知道」⇒ 维持改写。`pq_select mode=interval` 取证行尾追加 ` rewrite=%hs`（`none` / `max_quality` / `skipped_target_out_of_range`），把「区间查询的原始结论」与「兜底改写后的终值」分开暴露，`picked=` 与 `pq=` 因此可能相等也可能不等。`perf_quality_for_create` 本身保持无条件 `UltraQuality → MaxQuality`、不携带任何区间知识；区间否证只发生在 `rewrite_interval_pick` 这一处。`refresh_optimal_ranges` / `OptimalRangeCache` / `render_range_contains` / `pick_quality_from_ranges` / `range_upper_tolerance` 零改动。

**验证（E1，宿主单测）**：`NgxShapeGuardTest` 15 checks / 0 failures（判据数 14 → 15，新增一条三腿守卫：函数定义唯一在 `.cpp`、声明唯一在 `.h`、后端零引用；其变异自检 22 个变异全部被捕获）；`NgxDecisionsTest` 203 例 0 失败；`--selfcheck` 92 checks / 0 failures；`--ledger` 41 条全绿；`ctest` 7/7；差分夹具 `declared-difference` 200 例、`3769 checks / 0 failures`。三条夹具变异各自打红、逐条恢复后复绿：① 把比例阈值 `ratio > 3.0f` 改成 `>=`（6 处失败）；② 去掉 `!render_range_contains(...)` 的 `!`（7 处失败）；③ 把 `ranges_ok == 0` 改成 `<= 1`（24 处失败）。单测 CHECK 调用点 135 → 217。发布 DLL `748032 B`、`DllMain` 归属 `Dx11FsrBridge.cpp.obj`、`kLogMarkerCount` 保持 15。

**验证（E2，实机）**：新 DLL 部署后单局 10 分 27 秒 / 90137 帧，`pq_select mode=interval picked=0 … ranges_ok=5 rewrite=none` 恰 1 行；对照旧 DLL 基线同局 ` rewrite=` **0 行** ⇒ 新字段确已编入产物（不是「只 Linking 没重编」）。`mode=interval` 1 条 == `rewrite=none` 1 条、`rewrite=max_quality` 0 条、`rewrite=skipped_target_out_of_range` 0 条；`picked=4` 0 次；同 `(dw, dh)` 最近一块 `pq_range` 5 行与 `ranges_ok=5` 自洽、`pq=0` 区间 `1920x1080 .. 3840x2160` 含 `r=1920x1080`；无 `0xBAD00010`、无 `create_feature ok=0`、Windows 应用日志无 `YuanShen.exe` 的 1000/1001/1002。选档结果 `picked=0` / `pq=0` / `create_feature ok=1` 与旧 DLL 逐项相同 ⇒ 搬家未改变出口③ 的结果。

**诚实边界**：「放弃改写」这一分支在真机**不可达** —— 本机驱动不返回 UltraQuality（`pq=4`）那一档的区间（`ranges_ok=5` 而非 6），`picked=4` 出现 0 次，故 `rewrite=max_quality` 与 `rewrite=skipped_target_out_of_range` 两个取值只有 E1 证据。实机只能证明「字段已编入且分支未触发、行为与基线一致」，不能证明分支本体正确。

**相关代码位置**：`Dx11FsrBridge/NgxParamMap.cpp` 的 `quality_from_ratio` / `perf_quality_for_create` / `rewrite_interval_pick` / `decide_create_quality`；`Dx11FsrBridge/NgxParamMap.h` 的对应声明与 `QualityDecision`；`Dx11FsrBridge/NgxBackend.cpp` 的 `resolve_create_quality` 薄转发与 `pq_select mode=interval` 日志格式串；`Dx11FsrBridge/NgxParamMapTest.cpp` 与 `NgxDecisionsTest.cpp` 的骨架场景与声明差异用例；`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 T-14 守卫。

---

### NGX 归还动作有了独立日志行与可复现的强制放手手段（2026-12-01）

**解决提交**：《diag(ngx): 归还路径加一次性日志并支持强制放手诊断开关》

**结论**：`dispatch` 的全局放手早退步在 `destroy_instance()` **之后**打一行 `ngx_core let_go destroy_called=1 inst=0x<句柄> had_feature=<0|1> had_pool=<0|1>`，外层是既有的一次性闸门 `if (!g_let_go_released)` ⇒ 一次 DLL 装载内至多一行；`had_feature` / `had_pool` 是归还**之前**的快照（在闸门赋值之前取），因此能区分「真的建过 feature / 池」与「空手归还」。同批新增编译期宏 `DX11FSRBRIDGE_FORCE_NGX_RELEASE`（`option(... OFF)`，只作用于诊断构建）在 `ensure_init` 成功尾部把 `g_release_all` 由 0 置 1，使放手分支在一次会话内必然被走到 —— 这是「能复现地观测归还」的手段；不改变任何既有判据语义、不改 9 个既有 `g_release_all` 写点、不改 `destroy_instance()` 与 `release_pool_resources()`。

**验证（E1，宿主单测）**：`NgxShapeGuardTest` 14 checks / 0 failures（T-8 新增标记 `ngx_core let_go `、声明次数 1，合计 17 / 基线 17；T-13 e 腿守卫体 8 行 == { 快照2 闸门 调用 日志2 }）；`--selfcheck` 0 failures（N15–N20 全被 T-13 捕获）；`NgxDecisionsTest` cases=203 / failures=0；`--selfcheck` 92 checks / 0 failures；`--ledger` 41 条全绿且实读行数 6898 == `kBackendLines`；`ctest` 7/7。发布 DLL 749056 B、`DllMain` 归属 `Dx11FsrBridge.cpp.obj`；`build-package-bridge` 的 `build.ninja` 中 `DX11FSRBRIDGE_FORCE_NGX_RELEASE` 命中 0 次，诊断构建命中 11 次。

**验证（E2，实机）**：正常局 `ngx_core let_go ` **0 行**（同局 `init ok=1` / `create_feature ok=1` / `eval ok=1` 34 行 ⇒ 路径确实跑起来了）；诊断强制放手局两次独立启动各**恰 1 行** `let_go destroy_called=1 had_feature=1 had_pool=1`，分别位于 `init ok=1` 之后 87 ms 与 81 ms；放手后 204 s / 232 s 的窗口内 `ngx_in jitter=` / `ngx_out copy out=` / `ngx_core eval ok=` / `ngx_inst switch` 全为 0，无崩溃嫌疑行，Windows 应用日志无 `YuanShen.exe` 的 1000/1001/1002，两次相隔约 6 s 的截图显示画面持续更新、无黑屏花屏；回退到发布构建后 `let_go` 仍为 0 行。

**相关代码位置**：`Dx11FsrBridge/NgxBackend.cpp` 的 `dispatch` 全局放手早退步内的 `if (!g_let_go_released)` 块与 `ensure_init` 尾部；`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `kLogMarkers[]` / `kLogMarkerCount` / T-13；`Dx11FsrBridge/CMakeLists.txt` 的 `DX11FSRBRIDGE_FORCE_NGX_RELEASE`。

---

### `NgxHdr` 从三态 + auto 四级探测链收敛为两态 `{0,1}`（2026-12-01）

**解决提交**：《refactor(ngx): NgxHdr 改为两态 {0,1} 并删除 auto 四级探测链》

**结论**：`NgxHdr` 的合法域收窄为 `{0,1}`（`1` = 强制 HDR，`0` = 强制 SDR，默认 `0`）。`auto` / 空 / 无法识别一律映射为 `0` 并记 `config_warn` 位 `hdr_mode_invalid`，同时在配置快照里打一行 `ngx_core hdr_mode raw=%s effective=%d invalid=%d`（原始串 + 生效值 + 非法位）。auto 四级探测链（`refresh_hdr_probe_cache()` / `probe_displayconfig_hdr()` / 两个探测原子 / `resolve_is_hdr()` 的 auto 分支 / `ensure_init()` 的 DisplayConfig 探测）整段删除；`ngx_hdr_decision` 行删 `sw_known=` / `sw_hdr=` 两个字段，`src` 收敛为 `forced-on` / `forced-off` / `invalid-fallback` 三个值。`set_hdr(bool)` 旧接口、`g_swapchain_format` / `swapchain_format()`、`set_swapchain_hdr()` / `set_swapchain_format()` 的写入、`NgxHdr=1` 逃生舱均保留。（2026-12-05：`set_hdr(bool)` 已随死状态清理删除，见文末「`g_hdr` / `set_hdr` 死状态清理」条；本句「均保留」为 2026-12-01 时态）

**验证（E1，宿主单测）**：`NgxDecisionsTest.exe` 默认矩阵 203 例 0 失败；`--selfcheck` 92 checks / 0 failures（23 个内存变异）；`--ledger` 41 条全绿；`NgxShapeGuardTest.exe` 14 checks / 0 failures；`ctest` 7/7。

**验证（E2，实机）**：三局对照（`NgxHdr` = `0` / `1` / `auto`）逐条符合：`0` → `is_hdr=0 src=forced-off mode=0 flags=0xA`；`1` → `is_hdr=1 src=forced-on mode=1 flags=0xB`（逃生舱未受影响）；`auto` → `hdr_mode raw=auto effective=0 invalid=1` + `config_warn bits=hdr_mode_invalid` + `src=invalid-fallback`。三局均无 `sw_known=` / `sw_hdr=` 残留，无崩溃、无花屏。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `load_config()` 内 `NgxHdr` 读取块；`Dx11FsrBridge/NgxBackend.cpp` 的 `set_hdr_mode()` / `resolve_is_hdr()` / `build_create_flags()` / `log_config_snapshot()`；`Dx11FsrBridge/NgxDecisions.h` 的 `hdr_value()` / `hdr_source_name()`；`Dx11FsrBridge/NgxBackend.h` 的 `set_hdr_mode()` 声明与注释。

---

### 文档里的裸行号引用统一改为「符号名 + 特征串」定位（2026-12-01）

**解决提交**：《docs(open-issues): 裸行号引用改为符号名 + 特征串定位》

**结论**：本文件里所有指向**本仓库代码**的裸行号（`File.cpp:123`、`File.cpp` 后跟 `:123` 的相对写法）已全部改为按符号名/特征串定位；上游 SDK 头文件（`third_party/ngx/*.h`，按版本固定）与 2026-11-24 那张历史快照表保留原样（后者已就地标注「行号已失效，勿按之定位」）。同步在文件头加了「引用代码位置不写裸行号」的约定。

---

### 重建尾部的 `g_prev_key` 回写补上整块账本条目与对抗变异（2026-11-30）

**解决提交**：《test(ngx): 为重建尾部的 g_prev_key 回写补判据》

**结论**：`g_prev_key` 的两处回写现在**各自**有一条整块账本条目，互不误伤：
① `ensure_instance()` 的 `CrossReuse` 分支三行整块（8 空格对齐形态，早前已钉）；
② `switch` **之后**的重建尾部两行整块（`log_ngx_inst_switch(g_prev_key, key, dt);` + 4 空格缩进的 `g_prev_key = key;`），
本次新增，`count=1`、`E-3` 全局终值等价口径。
同批新增常驻对抗变异 **A-5-M6**：把 4 空格形态同长度改成 `g_prev_key = 0;`（行数不变），
要求 `--ledger` **恰好红新增这一条**、且 8 空格形态的三行条目不被误伤。账本条数 43 → **44**（`A-5` 由 10 条增至 11 条）。

**相关代码位置**：`Dx11FsrBridge/NgxBackend.cpp` 的 `ensure_instance()`（`CrossReuse` 分支与 `switch` 之后的重建尾部、
`g_prev_key` 定义、`log_ngx_inst_switch()`）；`Dx11FsrBridge/NgxDecisionsTest.cpp` 的 `kSideEffects` 中 `A-5` 条目与
`run_decision_selftest()` 的 `A-5-M6`

### `ensure_instance` 跨 key 复用动作块的三行补上整块账本条目（2026-11-30）

**解决提交**：《refactor(ngx): 把跨 key 实例复用判据搬进纯决策层》

**结论**：`CrossReuse` 分支里连续三行 `g_inst.first = true;` / `g_inst.last_used_tick = GetTickCount64();` / `g_prev_key            = key;` 原先只被账本条目的描述提到、子串里没有 ⇒ 把任意一行做同长度变异（`true`→`false`、tick→`0`、`= key;`→`= 0;`）时普通跑与 `--ledger` 都全绿。返工后登记为**一条三行整块**条目（`count=1`、`criteria` 取 `E-3`（全局终值等价）），三次同长度对抗变异均被判红；4 空格形态的 Rebuild 分支不在该条目内（见上文第 23 条，仍是待办）。

**相关代码位置**：`Dx11FsrBridge/NgxDecisionsTest.cpp` 的 L1 账本三行整块条目；`Dx11FsrBridge/NgxBackend.cpp` 的 `ensure_instance()` `CrossReuse` 分支三行块。

### Ninja + MSVC 的头文件依赖记录失效已由构建入口的码页闸兜住（2026-12-04）

**解决提交**：《chore(build): 构建入口加控制台码页闸与构建目录码页认证》与《chore(build): 补两条 $LASTEXITCODE 时序护栏注释》。

**结论**：`Build-OnlineInstaller.ps1` 与 `TextureLoader/build.ps1` 两个构建入口现在都先调 `Set-ConsoleCodePage65001` —— 把控制台活动代码页切到 65001 并**回读确认**（判据是「回读值 ≠ 65001 ⇒ 硬失败」，因为 `chcp` 失败时自身 exit=0 且回读的是原码页，靠空值或 exit code 都判不出来），随后对已存在的构建目录做码页自洽认证：三步（删 `CMakeCache.txt` → 在 65001 下重配 → **同一个 65001 环境内**执行 `--clean-first`）缺一不可、顺序不可换。

**仍然成立的判据**：验证任何头文件改动时，构建日志里必须出现 `Building CXX object …`；只有 `Linking` 就是没重编 —— hash 变化、DLL 大小变化、时间戳都不能替代这一条。

### 枚举型判据的出口可达性已写成会自我告警的断言（2026-12-04）

**解决提交**：无单独提交（规则随 `instance_reuse` 的矩阵一起落地）。

**结论**：这条从来不是待修缺陷，而是方法学纪律。落地形态：22 行覆盖表在 116 个字段对上全覆盖（「未覆盖 0」由机械枚举得出，不是写死）+ 6 例定向用例（`CrossReuse` / `CrossReuseSkipResources` 两个出口的唯一证人）+ `check_reuse_domain_pin()` 断言「22 行覆盖表到不了这两个出口」仍然成立 —— 一旦有人改覆盖表让它意外到达，判据就红，逼其重新核对覆盖故事。

**仍然有效的规则**：凡是输出是枚举 / 多出口的判据，覆盖表之外必须额外枚举完整输入域、数每个出口命中的格数、断言每个出口至少被一行或一例到达；定向用例的注释必须写明「它是哪个出口的唯一证人」，否则后来人删掉它时不知道删掉的是唯一覆盖。

### `NgxRenderPreset` 的 5..15 决定维持现状（2026-12-04）

**解决提交**：《docs(ngx): 修正 NgxRenderPreset 取值说明并登记废弃预设的静默回退风险》（把逐值语义写进两处配置注释）。

**结论**：**决策为维持现状** —— 不收窄接受区间、不新增告警位。三条理由：① 收窄区间是渲染行为变更（写 5 的用户从「得到 E」变成「回到 NGX 自选」），且会改变已发布 ini 的语义；② 新增告警位需要厂商语义映射，而头文件只是厂商声明、不是本仓库实测；③ `5..15` 全部原样交给 NGX，行为与改动前逐字节一致。

逐值语义（5/6 已废弃，7~9 与 14/15 会被 DLSS 回退，10~13 是当前有效预设）已写进 `Dx11FsrBridge/Dx11FsrBridge.package.ini` 与 `scripts/Deploy-Bridge.ps1` 的注释。若将来要改，须作为独立改动立项，并先补齐「NGX 对 5..9 / 14 / 15 的实际处理」的实机证据。

### `D*` 深度纹理在任何 bind 组合下都建不出 SRV（2026-12-04）

**解决提交**：无（结论性条目，实测来自深度格式映射批次）。

**结论**：真设备（RTX 4070 SUPER，FL 11_0，非 WARP）11×3 矩阵闭合 —— `D32_FLOAT`(40) / `D16_UNORM`(55) / `D24_UNORM_S8_UINT`(45) / `D32_FLOAT_S8X24_UINT`(20) 这类 `D*` 格式：带 `DEPTH_STENCIL | SHADER_RESOURCE` 建资源就连 `CreateTexture2D` 都失败（5/5 `0x80070057`）；只带 `DEPTH_STENCIL` 资源能建，但在这张资源上建任何 SRV 都失败（4/4）；只带 `SHADER_RESOURCE` 建不出资源。⇒ `D*` 不存在「既作深度缓冲、又能建出 SRV」的配置，桥侧无论怎么选视图格式都救不了。

**桥能做的**只有失败留痕（`depth_srv_fail` 带 `fmt=`，把静默 fail-open 变成可观测 fail-open）。真正支持需在资源创建侧解决（游戏用 `*_TYPELESS` 创建后按需建 `D*` DSV / typed SRV），不属本桥范围。

**残留**：跨厂商复现未做（结论只在 NVIDIA 一台机器上实测）。若有人报某 A 卡能建 `D*` 的 SRV，按同一 A/B 组方法重跑后再改本条。

### `depth_srv_fmt_unmapped` 的 Error 等级维持现状（2026-12-04）

**解决提交**：无（证据闭环 + 书面化取舍）。

**结论**：两份独立实机会话（合计 2,086 行日志）显示本场景的深度缓冲格式是 `DXGI_FORMAT_R32G8X24_TYPELESS`(19)，`depth_srv_fmt_unmapped` **0 行** ⇒ 健康会话不会产生这条 Error。现状**有意保留**：走独立限频槽（首 8 条、之后每 1024 条一条），调用位置在 SRV 重建判据之前（缓存命中时每帧一次 relaxed 原子加；关日志时零成本）。

**理由**：`depth_srv_fail` / `depth_srv_fmt_unmapped` 是「超分没生效」的唯一日志线索，观测性优先于省一次原子加。若将来真实深度格式变成 39/41 一类「保底恰好正确」的格式并真的刷出 Error，再按「降等级 / 挪位置」两条路单独立项 —— 后者是行为变更，须单独取证，不能与等级调整混做。

### provider 三态值与纯决策层的 `Mode` 已编译期绑死；位比较注释已收窄（2026-12-04）

**解决提交**：《refactor(ngx): 把 provider 三态值与纯决策层的 Mode 在编译期绑死》。

**结论**：① `kProviderAuto` / `kProviderNvidia` / `kProviderExternal` 现在各有一条 `static_assert` 与 `ngx_provider_pick::Mode::Auto / Nvidia / External` 绑死，任一侧改值（或插入、重排一项）即编译失败。此前两侧同值只靠注释，错位时 `clamp_mode()` 的 `default` 分支会把未识别的整数折回 `Auto` ——「只走外部实现」静默变成「先注册表后外部」，而日志里 `mode=` 打出来的正是 `Auto`。② 「本文件因此不做任何位比较」这条与代码不符的注释已收窄为「不做**判定用**位比较」，并就地写明：本文对 `raw` 仍有位读（`supported = (raw == 0)` 与 `flags=` 的位名拼装），那是日志取证、不参与准入判定。


### 主链失败返回补日志与 `qpc_us` 处置（原 §37，2026-12-04）

**解决提交**：《feat(ngx): 给四条静默失败路径补限频日志》。

**结论（补日志）**：四条静默路径现在各有一条限频日志（前 8 条全打、之后每 1024 条一条），各用独立槽位：

- `dispatch_step_feature` 的重试闸门 → `ngx_core create_feature retry_gate key_valid= key_equal= since_ms= prev_rc=`（锁存期内每帧走到，用于区分「还在等间隔」与「key 未变」）；
- `ensure_motion_src_srv` 的 motion 缺失 / 建 SRV 失败 → `ngx_core motion_srv_fail reason=null` 与 `reason=srv hr=0x…`（两条独立槽，否则一条的首现会被另一条吞掉）；
- `ensure_depth_src_srv` 的深度缺失 → `ngx_core depth_srv_skip reason=depth_null`（与「格式不在映射表」区分开）。

判据与返回值一字未动（A 仍 `return Stop`，B/C 仍 `return false`）；形状守卫的日志标记由 17 条增至 20 条（motion 那条 `declared=2`）。

**结论（`qpc_us` 处置 = 保留）**：原文写「6 处 `qpc_us()`（3 个计时点）」，**实测更正为：release 2 个计时点 / 4 次；diag 3 个 / 6 次** —— 输入拷贝计时在 `DX11FSRBRIDGE_ENABLE_DIAGNOSTICS` 内，release 分支只有 `CopyResource`。

微基准（`cl /O2`，5,000,000 轮 ×3 次）：release 形态 4 次 = **38.55 ns/帧**（0.0386 µs，占 16.7 ms 帧预算 **0.00023%**）；diag 形态 6 次 = **57.99 ns/帧**（**0.00035%**）。⇒ 比热路径红线那次事故（每 draw 2×QPC + 4 原子 ⇒ 7~8% 帧数）低四个数量级；删掉只省 0.0002%，却失去「输入拷贝 / Evaluate / 输出拷贝」三段耗时的唯一来源 ⇒ **保留**，也不再立项做「关/开探针」的整机 A/B（该实验自身的噪声远大于待测开销）。

**验证**：`ctest` 8 项全绿（`NgxShapeGuardTest` / `NgxShapeGuardTestSelfCheck` / `NgxDecisionsTest` / `NgxDecisionsLedgerSelftest` / `NgxParamMapTest` / `NgxProviderPickTest` / `NgxFeatureGateTest` / `NgxDepthSrvFmtTest`）；release DLL 758,272 → 758,784 B（+512 B，四条日志的字符串与分支），`DllMain` 归属不变；E2 实机冷启动 593 行、三条新日志 **0 命中**、`eval ok=0` 0 次、黄金段 **45 行 `PASS ×3`** 且与改动前逐行 diff = 0 —— 即健康会话完全不受影响。

**剩余**：原 §37 的第 3 项（字段清单收敛 / 参数袋读侧统一）未开工，已另立 §39；§39 已于 2026-12-05 关闭（见「已解决」节的「参数袋读侧的回读覆盖」条）。

### 深度格式映射表的两份表差异与未覆盖格式族：决定维持现状（原 §32，2026-12-04）

**解决提交**：无单独提交（决策条目；`NgxDepthSrvFmt.h` 的 9 行表与 `FfxBackend.cpp` 的 6 case 均保持原样）。

**结论：不扩表、不新开批次、不对齐两份表。** 三条依据：

1. 两份独立实机会话（1006 + 1080 行）里 `47` / `46` / `39` / `56` / `22` 命中**全为 0**；`19` 出现 105 次（全部在 `ngx_in` 的深度槽）、`41` 出现 104 次（全部在 `ffx12_dispatch` 的深度槽 —— 那是静态默认值镜像，不是真实游戏格式）。`47` 的「实测可达」来自 11×3 宿主探针矩阵，不是游戏样本 ⇒ 扩 `47 → 46` 仍缺「真实游戏出现过该格式」这一层证据。
2. 本条自定的规则是「每一扩一行都要独立取证（探针 + 实机），不许凭族表推测扩」⇒ 拿到游戏侧样本之前不扩。
3. 两份表**结构本就不同**（`FfxBackend.cpp` 的 `GetDesc` 在重建判据内、且该 TU 没有限频日志基建），不能共用一张表 ⇒「不一致」不是缺陷，不需要对齐。

**已写清的关键事实（避免后来人重新推导）**：`X24_TYPELESS_G8_UINT`(47) 是 `SRV`-only 可达资源（`DS` / `DS|SRV` 都 FAILED、纯 `SRV` OK），当前落 `default` 得到 `R32_FLOAT` 视图 ⇒ 实测 `E_INVALIDARG`（异族）⇒ 必失败；它的正确映射是 **`47 → R24_UNORM_X8_TYPELESS`(46)**。`R32_TYPELESS`(39) 落 `default` 得 `R32_FLOAT` 与 39 同族 ⇒ 碰巧正确，无需登记。`R32_FLOAT`(41) / `R16_UNORM`(56) / `X32_TYPELESS_G8X24_UINT`(22) 未取证（41 保底同族 = 正确；56 / 22 保底异族 = 必失败）。

**重新开启的条件**：实机日志里出现 `fmt=47`（或 `0x2F`）/ `0x038`(56) / `0x016`(22) 时，按「独立取证 + 单独一次改动」推进 —— 尤其 56 / 22 一旦真出现就必失败。

### `ffx12_dispatch` 的 `fmt=` 在 ngx 后端下改为显式「不适用」（原 §36，2026-12-04）

**解决提交**：《feat(diag): ngx 后端下 ffx12_dispatch 的 fmt= 不再镜像初值》。

**做法（§36 的选项 ②）**：保留该行、位置与条数不变，在 `backend=ngx` 时改打 `fmt=-/-/-/-` 并追加 `fmt_src=init_mirror`；`backend=ffx12` 分支的拼接与改动前**逐字节相同**（token 级 1950/1950 一致，12 组输入求值全等）。

**为什么不选选项 ①（把整条日志搬进 ffx12 路径）**：那会改变 ngx 会话的日志行序列，需要重采全部基线，收益（少一行日志）远小于风险；选项 ② 只改一行内容，行数与出现时机都不变。

**原文两处事实需更正**：
1. 原文写「`g_input_*_fmt` 的全部写点都在 `FbBackend::ensure_pool()` 里」—— 实际是**两处**：`ensure_pool()` 内一处与 `dispatch_gpu_shared()` 内一处；两处都在 `ffx12::dispatch` 的 ngx 分流早退之后，故「ngx 下是初值镜像」的结论不变。
2. 原文写「唯一可信的格式观测源是 `ngx_in` 行的 `fmt=`」—— 该行只有 color / depth / motion **三个**槽位，**output 格式没有观测源**（真要看输出格式只能另加日志，本批不做）。

**验证（E2 实机，冷启动会话）**：

- `backend=ngx` 会话里 `ffx12_dispatch` 行的 `fmt=28/41/34/28` 命中 **0**；`fmt=-/-/-/- fmt_src=init_mirror` 命中 **= 该行条数**（9~10 条，随会话长度）；
- `ngx_in` 行的 `fmt=23/19/23` 仍在（9~10 条）；`eval ok=0` / `release_all` / `dev_removed` 命中 **0**；
- 该行的字段结构与改动前相比**只多一个 `fmt_src` 键**，其余 36 个键的名称与顺序逐一同序；
- 黄金段 **45 行**、`PASS ×3`，与改动前逐行 diff **= 0**。

**为什么「总行数精确相等」没被当作判据**：同一冷启动流程的两次会话总行数分别为 603 / 615 行（`ffx12_dispatch` 条数 9 / 10），差异来自会话帧数而非本改动 ⇒ 该判据不可用；改用上表的结构比对。

**NOT VERIFIED**：`backend=ffx12` 会话未实机跑（改动分支的逐字节同构由代码 token 比对 + 12 组输入求值保证，不是实机证据）。

### `ensure_depth_src_srv` 的 desc 每帧内省改为身份缓存（原 §31，2026-12-06）

**解决提交**：《refactor(ngx): 深度 t0 视图的 desc 改为身份变化时才取》（`git log --oneline --grep="深度 t0 视图的 desc"` 可定位）

**结论**：`ensure_depth_src_srv` 原先每帧无条件 `GetDesc`（一次虚调用 + 一整份 `D3D11_TEXTURE2D_DESC` 拷贝），而 `ensure_motion_src_srv` 与 `FbBackend` 的同类实现都只在纹理身份变化时取。本次对齐：`GetDesc`、尺寸缓存、格式映射与 unmapped 日志整体移入重建分支；重建分支入口先把 `depth_src_w/h` 置 0（照 `FbBackend` 的既有写法）。缓存命中路径不再有任何 D3D 调用。

**判据前提**：同一 `ID3D11Texture2D` 对象 ⇒ 同一份 desc —— 依据 D3D11 API 契约（资源创建后 `Width/Height/Format` 不可变，无 resize 接口；`ResizeBuffers` 只作用于 swapchain 后备缓冲且会重建资源对象）。

**验证（E1）**：六道门全绿；diff 逐行核对缓存命中路径无 `GetDesc` / `CreateShaderResourceView`。

**验证（E2，实机）**：`FbBackend=ngx`、发布构建、`NgxLogLevel=1` 单局。`ngx_core create_feature ok=1`；深度相关失败行为 0 条（`depth_srv_fail` / `depth_srv_fmt_unmapped` / `depth_srv_skip` 均未出现）；NGX 标记的种类与条数与改动前同一配置的对照运行**完全一致**（`ngx_core`×24、`ngx_hdr_decision`×1、`ngx_inst`×1、`ngx_vt_guard`×1、`ngx_zero_copy`×3）；无崩溃标记，画面正常渲染。

**已知未验证 / 遗留**：① 帧成本收益**无法测量**（本机 PresentMon 非管理员运行直接 exit=1、ETW 采集需管理员权限，且 §二.5 禁止在每帧路径加计时探针）——本改动只声称「每帧少一次虚调用与一次结构拷贝」这一代码层面可数的事实。② `depth_srv_fmt_unmapped` 日志节奏由「每帧（限流后）」变为「每次重建一次」；格式是纹理属性而非每帧事实，每次重建记一次足够定位。③ 地址复用（游戏释放纹理、新纹理落在同一地址、裸指针比对假命中）为**既有风险**，与 `ensure_motion_src_srv` / `FbBackend` 暴露面一致，根治需引用计数或代次计数，另立项。

### D3D11 Reactive Mask 同实例热切一致性（原 §41，2026-12-29）

**解决提交**：《fix(ngx): 修复 D3D11 Reactive Mask 同实例热切的着色器选型与参数解绑》（`git log --oneline --grep="修复 D3D11 Reactive Mask 同实例热切"` 可定位）

**结论**：`NgxShaders.cpp` 改为按需懒编无蒙版/合并 PQ 双侧变体并同步选型（失败仅置设备级 attempted，不锁存主链）；`NgxParamGuard.h::set_frame_params_batch` 改为每帧无条件写 `BiasCurrentColorMask`（未启用或本帧未产出有效蒙版时显式写 `nullptr`）；`NgxBackend.cpp` 将 `g_use_reactive` 原子化并引入帧内快照与 `FrameReactiveScope`、关→开边沿复位 `reactive_fallback_failed`、区分 2/3 UAV `pq_merged_input` 日志，且仅在当帧实际写出有效蒙版时绑定纹理。

**验证（E1）**：新增 `NgxReactiveHotToggleTest`（未修复前 197 项 46 失败 → 修复后 199 项 0 失败，覆盖硬件与 WARP、旧池按需懒建、反复切换、独立派发回退、强制 R8 分配失败降级与边沿重试、设备重建、SEH 守卫）；六道门禁全绿（`ctest` 25/25）。

**验证（E2，实机）**：RTX 4070 SUPER / HDR10 PQ 链 / `1920x1080->3840x2160` / `preset=12` 下同实例经 OSD 完成冷关→热开→热关→再热开，日志按序切出 `merged_2uav/motion_2uav` `1→0→1→0` 与 `pq_merged_input variant=2→3→2→3`，零池重建、零 feature 重建、零错误；玩家目视画面正常。非 PQ 普通合并与独立派发回退路径的实机热切未单独复测（已由 E1 覆盖）。

### HDR10 下 NGX 的 PQ 转换与零拷贝成本分离：保留 FP16（原 §42，2026-12-29）

**解决提交**：无代码改动（实测决策关闭；见本条目记录）。

**结论**：在 RTX 4070 SUPER / HDR10 / 4K DLAA（`3840x2160->3840x2160`、`NgxRenderPreset=0`、`NgxDlssgMode=2x`、`NgxMvPrecisionUpgrade=1`、`color_fmt=11 out_fmt=23`、无诊断构建）下完成两组配对实测（`A–B–B–A` 与 `B–C–C–B`，共 8 局）：
- **A**（`FbPqChain=1, NgxZeroCopy=1`，`flags=0x4B`，`pq_merged_input variant=2`，`pq_direct_uav_output=1`，`used_in/out=0`）：均 `134.30 FPS`（`134.3 / 134.3`）、均显示帧时间 `7.445 ms`、均上采样 `2.190 ms`；
- **B**（`FbPqChain=0, NgxZeroCopy=1`，`flags=0xA`，`used_in=1, used_out=1` 双向零拷贝）：A–B–B–A 均 `138.35 FPS`（`138.3 / 138.4`）、`7.230 ms`、`2.080 ms`；B–C–C–B 均 `138.25 FPS`（`138.1 / 138.4`）、`7.235 ms`、`2.065 ms`；
- **C**（`FbPqChain=0, NgxZeroCopy=0`，`flags=0xA`，无零拷贝）：均 `134.20 FPS`（`134.1 / 134.3`）、`7.450 ms`、`2.195 ms`。

**归因与决策**：`B − A`（`+4.05 FPS` / `-0.215 ms`）与 `B − C`（`+4.05 FPS` / `-0.215 ms`）完全吻合，`A − C` 仅 `+0.10 FPS` / `-0.005 ms`（落在重复波动内）。A 组相对 B 组的帧率差来自 PQ 链阻断双向零拷贝，而非 FP16 中间纹理或融合 PQ 编解码本身拖慢。结合 K 预设依赖 PQ 线性链修复拖影的实际画质需求，决定**保留 FP16、不再试验 `R11G11B10_FLOAT`**。

**已知未覆盖（NOT VERIFIED）**：本次 8 局仅覆盖 4K DLAA 档位，未测 `1920x1080->3840x2160`；帧率数据来自内置 OSD 浮窗，缺少管理员 PresentMon 的独立 P99 与 GPU Busy。

### DLSS-G 膨胀在低速背景扭曲与高速黑环之间的取舍（原 §43，2026-12-29）

**解决提交**：《fix(dlssg): 将 auto 膨胀升级为双来源轮廓与相对速度自适应方案》（`git log --oneline --grep="双来源轮廓与相对速度自适应"` 可定位）

**最终方案**：保持默认 `NgxDlssgDilateMv=auto` 及 `off/0`、Manual `1..16` 语义不变，SR 输入与发布配置键不变。`auto` 路径改为独立 2D 计算着色器 `kDilateMvVel3cHlsl`（48 B CB，内层循环零新增 MV 读取，资源/SRV/熔断与布料深度补全及旧两遍路径隔离，失败自动回退旧两遍 `algo=legacy`）：
- **双来源轮廓边界**：动态前景边界（原始运动纹理 `B > 0.5`，相对断层阈值 `2%`）∪ 静态强深度断层边界（`B <= 0.5`，相对断层阈值 `15%`），配合按 X/Y 轴独立评估的抗断崖单侧背景梯度与 LDS 深度极值早退（含 IEEE-754 舍入裕度）；
- **选点与遮挡**：按整数显示像素平方距离选最近轮廓点（等距取最大反向 Z，行优先破平局），沿对称步进射线阻断更近遮挡物穿透；
- **各向同性速度自适应宽度**：以 `cd.mvec_scale` 换算每真实渲染帧的相对显示像素速度 `v`，`v < 2 px`（静止或同向同速）直接保留原始深度与 MV，中高速按 `ceil(0.5 * v)` 精确整数换算输入像素半径并达原 `auto` 满半径上限；元数据缺失或非有限 MV 自动 fail-open 回退满半径，深度与 MV 始终同源成对输出。

**被证伪并修正/回退的尝试**：
1. 仅限 `B > 0.5` 作为膨胀来源：4K 同机位实机对照下角色与地面干净，但静态拱形栏杆（`B <= 0.5`）失去保护出现对称细点状虚黑线；已由双来源轮廓边界修复。
2. 法向投影高速切向 `1 px` 薄层方案：离线精确匹配 `740 / 1,320 / 2,004` 覆盖数，但 4K 实机下角色双手/左袖/裙角、小精灵外缘与右侧拱形栏杆重新出现暗轮廓虚影与涂抹；已按规则回退至各向同性速度自适应方案。

**验证（E1 + E2）**：
- **E1**：新增 `NgxDlssGDilate3aTest`（`49/0`）、`NgxDlssGDilate3bTest`（`122/0`）、`NgxDlssGDilate3cTest`（`86/0`），硬件 D3D11 全场景 GPU vs CPU `0 mismatch`（覆盖 `240x240` 4K/1080p/1440p 速度曲线、同速平移 `0` 改写、静态拱形栏杆、连续斜坡与 5% 小台阶 `0` 改写、多层柱穿透 `0`、非等比缩放、NaN MV fail-open 及 `R10G10B10A2_TYPELESS`/`UNORM`/`R16G16B16A16_UNORM`）；`NgxDlssGTest` `9018/0`；六道离线门禁全绿（`ctest` `28/28`）。
- **E2**：4K HDR10 实机 `algo=vel3c`、`mvscale=1,1`、`sl_dilated=1`（`legacy=0`、`fail=0`、`sl_err=0`），静态拱形栏杆无虚黑线，人物、黑飘带与地砖斜缝干净锐利，无旧 `auto` 大块糊晕；同版本切换至 `1920x1080 -> 3840x2160` 运行并正常退出，无回退或报错。

**已知未覆盖（NOT VERIFIED）**：性能开销未作管理员 PresentMon 外部 A/B 对照（不声称帧率收益）；同进程内由 4K 切至 `1080p -> 4K` 后因 `dlssg_mv_dilate_active_3c` 为进程级单次日志未重复打印 `radius=3` 行；旧两遍回退路径的合成 NaN 深度未单独修改（本轮新 `3c` 着色器已改用按位有限值检查）。

### NGX D3D12 创建失败后仅切换超分预设无法重试（原 §45，2026-12-29）

**解决提交**：《fix(ngx12): 将实际创建超分预设纳入 D3D12 可重试失败快照》（`git log --oneline --grep="实际创建超分预设纳入 D3D12 可重试失败快照"` 可定位）

**结论**：扩展 `Ngx12Backend.h::should_retry_create`（尾随默认参数兼容原 8/9 参调用）并新增纯逻辑 `CreateFailLatch`，统一收口失败锁存字段。`Ngx12Backend.cpp::dispatch` 单次原子读取并归一化 `want_preset`，串联变化判定、`create_fail_latch.allow_retry` 与 `create_pool_and_feature`，删除创建函数内部的第二次原子读取，全部 `record_feature_fail` 与 3 处 `create_feature ok=` 日志统一记录同一实际预设快照；创建成功与 `release_device_objects_locked` 清零锁存及 `created_render_preset`，`release_feature_and_pool_locked` 保留锁存。非可重试失败仍不因仅改预设重试，`NgxDlssgRenderPreset` 未写入 SR 重试键。

**验证（E1）**：独立前置审核与代码审核均为 `PASS_WITH_NOTES`；MSVC Release 构建 `Dx11FsrBridge` 与 `Ngx12BackendTest` 通过（`DllMain` 归属 `Dx11FsrBridge.cpp.obj`，`2037760 B`）；`Ngx12BackendTest` `482/0`（覆盖可重试仅改预设退避前后、非可重试阻塞、非法预设钳制等价、时钟回退、成功清锁与单快照生命周期仿真）；六道离线门禁全绿（`ctest` `29/29`）。

**已知未覆盖（NOT VERIFIED）**：本机当前运行 `d11_direct` 路径，缺少 `d12_opti` 实机 E2 验证；`g_preset_ever_written` 为文件内静态状态，未直接做纯逻辑单测。

### NGX D3D12 队列排空失败时的资源延后与单次回收（原 §44，2026-12-29）

**解决提交**：《fix(ngx12): 队列排空失败时延后并单次回收 D3D12 资源池与 Feature》（`git log --oneline --grep="队列排空失败时延后并单次回收"` 可定位）

**结论**：在 `Ngx12Backend.h` 新增零依赖排空结果分类（`QueueDrainStatus` / `RetireAction` / `FencePollResult` / `QueueDrainOutcome` / `decide_retire_action`）与固定容量（`kCap = 4`）受限退休队列 `RetiredGenerationQueue`。`Ngx12Backend.cpp` 以 `drain_queue_for_retire_locked` 严格区分已完成、超时、Signal 失败、设备移除与进程退出（`<=100ms` 切片检查 `g_exiting`），未确证排空时将整代池/Feature/直写缓存与所属 `ID3D12Device`/目标 `ID3D12Fence`/单调 `fence_id`/`queue_id` 移入受限退休队列，仅在同一围栏确认达标或设备移除后先清槽再单次回收；`release_device_objects_locked` 通过 `find_pending_for_queue` 一并移交设备级在途 GPU 对象与 4 个围栏事件句柄，避免 `SetEventOnCompletion` 未触发前提前 `CloseHandle`；`create_pool_and_feature` 在入口退旧非 `Idle`、同队列积压或创建前排空失败时中止并严禁重置 `g_cmd_alloc[0]`，提交后失败统一移交 `feat` 退休且不短路 `check_and_handle_device_removed_locked()`；退出路径严格执行 `DetachForExit` 零 `Release`/零 `CloseHandle`/零 `destroy_params`/零 `on_device_lost`。正常 `Present` / `dispatch` 同步顺序不变。

**验证（E1）**：独立前置审核 3 轮最终 `PASS`，独立代码审核 2 轮最终 `PASS_WITH_NOTES`；MSVC Release 构建 `Dx11FsrBridge` 与 `Ngx12BackendTest` 通过（`DllMain` 归属 `Dx11FsrBridge.cpp.obj`，`2060288 B`）；`Ngx12BackendTest` `606/0`（覆盖已完成、超时后异/同围栏隔离、Signal 失败回退与 pinned 阻塞、设备移除与设备级对象/事件句柄随包回收、5 连调幂等、满槽上限与退出 `Detach`）；六道离线门禁全绿（`ctest` `29/29`）。

**已知未覆盖（NOT VERIFIED）**：本机当前运行 `d11_direct` 路径，缺少 `d12_opti` 实机 E2 验证与真实驱动 TDR/排空超时复现条件；`Ngx12BackendTest` 场景 3A/5 验证的是纯逻辑契约模型，非依赖 D3D12 类型的生产函数直链。
