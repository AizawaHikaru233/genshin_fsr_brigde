# 未解决问题与待办

> 本文件是仓库内**唯一**的待办载体（见 `AGENTS.md` §一.7）。
> 只记**尚未解决**的事项，每条按「现状 / 影响 / 推进需要什么 / 相关代码位置」写全，读者不看别处也能接手。
> **改动历史不在这里**：某段代码为什么是现在这样，用 `git log` / `git blame` 查。
> 条目关闭后直接删除；要留结论就移入文末「已解决」，并注明解决它的提交。
> **章节号一经分配不再复用** —— 条目删除后编号留空（例如 13 之后直接是 16），因为代码注释按编号引用，重编号会让旧注释指向错误条目。

最后更新：2026-12-07

---

## 10. NGX 路径的独立 motion 解码 CS 读错 b0 槽位（把 `depth_scale` 当成了 `flip`）

> **状态（2026-11-28）**：代码已修（E1 已过），**实机 E2 仍待做** —— 该路径没有运行时开关
> 能强制进入，见下文「推进需要什么」。

**现状（修复前的状态，按 §一.5 保留作历史）**：`NgxBackend.cpp` 的 `upload_cb()` 每个实例只维护一份 16 B 常数缓冲，写入布局是
`{depth_scale, flip, 0, 0}`（`b0.x = depth_scale`、`b0.y = flip`），调用点注释也一直声称
「flip 在 b0.y」。但独立 motion 解码 CS 用的 HLSL（`Ffx12ShaderSource.h` 的
`g_motion_decode_d11_hlsl`）里 `MotionParams` 只声明了一个 `float g_flip` ⇒ 它实际读的是 **b0.x**，
也就是 `depth_scale`。用 `fxc /Fc` 反查编译产物可确认：`g_flip` 的 offset 是 0（不是 4）。

**影响**：`NgxDepthScale=1.0`（默认）时 `depth_scale == flip == 1.0`，两者数值相同 ⇒ 症状被掩盖。
一旦把 `NgxDepthScale` 调成非 1（该键自 2026-11-17 起可配），motion 矢量会被乘上 `depth_scale`
⇒ 运动幅度错误 ⇒ 动态场景糊/拖影，而日志没有任何异常（`mv_decode=1` 照常打印）。
2026-11-27 起默认走合并派发（`dispatch_merged_cs`，读 `b0.y`，取值正确），因此在
**合并派发不可用**（合并 CS 编译失败 / 两条输入不同尺寸 / 合并 b0 未建成）**且** `NgxDepthScale != 1`
的组合下才会暴露。两套路径对同一个参数取不同值，这个状态本身也需要消除。

**2026-11-28 更新：代码已修，实机验证仍待做。**

- **采用的方案（第三方案）**：给每个 NGX 实例加**第二份** 16 B 常数缓冲 `motion_cb`，只写
  `{flip, 0, 0, 0}`（即 `b0.x = flip`），**只由** `dispatch_motion_cs()` 绑定；共享的 `inst.cb`
  （写 `{depth_scale, flip, 0, 0}`）继续服务 `dispatch_depth_cs()` 与 `dispatch_merged_cs()`。
  新增上传点 `upload_motion_cb()` 带「值没变就跳过」的缓存（初值 `quiet_NaN()` ⇒ 首帧必上传一次），
  `flip` 当前恒 `1.0f` ⇒ 每个 `motion_cb` 对象只上传一次，每帧代价是一次浮点比较、不新增 D3D 调用与日志。
  选择理由：一份缓冲的 `b0.x` 只能放一个值，而 `DepthParams` 读 `b0.x`、`MotionParams` 也读 `b0.x`
  ⇒ 只要两条 CS 共用一份缓冲，必然有一方读到别人的值。加一份 16 B 缓冲是唯一既不改 HLSL、
  不动 Ffx12 侧、也不让任何一方将就对方槽位的做法。
- **与下文「另一个办法」的关系**：那里否决的是「让 `upload_cb` 在**同一份**缓冲里把 `b0.x` 写成 flip」
  —— 那确实会与深度 CS 抢槽位。独立第二份缓冲不共享槽位，不在否决范围。
- **E1 离线实测**（真卡 RTX 4070 SUPER，D3D11，探针直接 `#include` 生产头里的三条 HLSL 字符串，
  不复制公式）：修复前 `PASS=32 FAIL=9`，9 个 FAIL 全是 `depth_scale != flip` 时 `u1`(motion) 全像素不同，
  `max_abs` 与 `depth_scale` 成正比（`ds=2` 正好 2 倍、`ds=0.5` 正好一半 —— 与「读的是 `b0.x`」一致）；
  改成「共享 cb 写 `{depth, flip}`、`motion_cb` 写 `{flip}`」后同一探针 **`PASS=43 FAIL=0`**，
  两条派发路径在 `flip=0` / `flip=-1` / `ds=2` / `ds=0.5` / 奇数尺寸 / 1×1 下逐位等价。
  `D3DReflect` 读**编译产物**确认 `MotionParams` 的 `g_flip` `StartOffset=0`、`MergedParams` 的
  `g_depth_scale@0` / `g_flip@4`。
- **分级 L2**：改动在 `NgxBackend.cpp` 的资源生命周期与上采样主链上（多 1 个 `ID3D11Buffer` + 1 个浮点缓存字段）。
- **E1 的边界（不要读成端到端已验证）**：探针是对生产上传语义的**复刻**，不调用 `upload_*` / `dispatch_*`
  生产函数 ⇒ 它证明「按新语义填两份 cb 后两条路径逐位等价」，生产接线本身靠构建 + 代码审查 + 独立审核。

**推进需要什么（2026-11-28 更新后）**：

- **已完成**：上面「采用的方案」已落进代码，E1 证据见上。
- **仍待 ①（实机 E2）**：该路径只在「合并派发不可用」时走，而 `g_merged_cs`（现位于 `Dx11FsrBridge/NgxShaders.cpp`）只由「合并 CS 编译/建对象
  是否成功」决定，**没有任何运行时开关**能强制关掉合并派发 ⇒ 实机上无法主动进入这条路径做端到端验证。
  要补 E2，需要先加一个诊断入口（例如按 ini 键或环境变量跳过合并派发），而那本身是另一处改动。
- **仍待 ②**：`NgxDepthScale` 取 1.0 / 2.0 的画面复测 —— 依赖 ① 的可达性。
  `Ffx12MotionDecode=1` 的平方解码方向与本次改动无关（Ffx12 侧未动），不再列在这里。
- **关联**：同型的镜像隐患在 Ffx12 后端仍然存在（depth 提取与独立 motion 共用同一份 `motion_cb`），
  当前不可达，见 §16。

**相关代码位置**：`Dx11FsrBridge/NgxBackend.cpp` 的 `NgxInstance::motion_cb` / `motion_cb_uploaded_flip`、
`create_pool()`（两份 16 B 缓冲的创建）、`release_pool_resources()`（两份缓冲一起复位）；
`Dx11FsrBridge/NgxShaders.h` 与 `Dx11FsrBridge/NgxShaders.cpp`（提交 `0f877e0` 拆出）的
`upload_cb()` / `upload_motion_cb()`、`dispatch_motion_cs()`、`dispatch_merged_cs()`；
`Dx11FsrBridge/Ffx12Backend.cpp` 的 `dispatch_gpu_shared()`（两次派发段，本次未动）；
`Dx11FsrBridge/Ffx12ShaderSource.h` 的 `g_motion_decode_d11_hlsl` 与 `g_depth_motion_merged_hlsl`。

---

## 13. `Ffx12ZeroCopy` / `Ffx12ZeroCopyOutput`（输入/输出零拷贝，实验键）只在 NVIDIA / AMD + native 同步路径生效

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段提供 `Ffx12ZeroCopy`（输入颜色零拷贝，默认 `0`）与 `Ffx12ZeroCopyOutput`（输出 RT 零拷贝，默认 `0`，依赖 `Ffx12ZeroCopy=1`）。开启且 `Ffx12Backend=native`、`Ffx12AsyncUpscale=0` 时，桥在 `ID3D11Device::CreateTexture2D` 里给候选颜色/输出纹理加 `D3D11_RESOURCE_MISC_SHARED | SHARED_NTHANDLE`（不改 BindFlags），D3D12 侧直接打开共享纹理供 FFX 读输入 / 写输出，跳过每帧对应的 `CopyResource`；深度/运动、NGX 后端、异步模式一律走原路径。输入侧预算为进程生命期最多 16 张 / 256 MiB（张数上限 2026-11-28 由 8 抬到 16，依据见下「已知缺陷」段的 E2 观测）。

**厂商门禁（2026-11-28 建立；2026-12-04 扩展至 AMD）**：该键**只在 NVIDIA（`0x10DE`）与 AMD（`0x1002`）上生效**。桥在**首次**纹理创建时按「首个成功路由的适配器厂商」判一次（每进程一次，结论粘滞），其余厂商（含 Intel 与厂商未识别=0）时：不注入共享标志、不下调候选/预算，并同时关掉后端的输入/输出零拷贝请求位 ⇒ 渲染与后端口径都与键=0 相同；日志只留一条 `zc_vendor_gate vendor=0x…. supported=0|1 need=0x10DE|0x1002 action=allow|deny zc_req=on|off out_req=on|off backend=native|ngx async=0|1 inject=on|off inject_out=on|off reason=…`。

> 注意：非放行厂商 + 键=1 时日志里仍会看到 `vtable_clone_result what=device … patches=3`（键=0 为 2）并多出 `device_extended` 的补丁与 5 条 `texture_device_interface_hook` DEBUG —— 纹理钩子照装、门禁在钩子内部把关，**这是预期差异**，不是门禁失效。

**已实测（2026-11-28 RTX 4070 SUPER + 2026-12-04 RX 9070 XT）**：

- **AMD（2026-12-04，AMD Radeon RX 9070 XT，`0x1002` / `0x7550`）**：
  - **E1 离线探针**：输入 `1920×1080` `fmt23` `bind=0x28` `misc=0x802` → D3D12 `OpenSharedHandle` + typed SRV 读 `d11_srv=1 open=1 d12_flags=0x21 diff_bytes=0`（8,294,400 B 全字节一致）；输出 `3840×2160` `fmt23` `bind=0xA8` `misc=0x802` → D3D12 typed UAV 写 → D3D11 读回 `open=1 allow_uav=1 d12_flags=0x25 diff_bytes=0`（33,177,600 B 全字节一致）；同卡 GPU 时间戳测得两路 `CopyResource` 中位数 `8.64 + 25.52 = 34.16 µs/帧`。
  - **E2 实机**（发布构建 + `Ffx12AsyncUpscale=0` + `Ffx12ZeroCopy=1` + `Ffx12ZeroCopyOutput=1` + `upscale=debug`，约 1.5 分钟 / `19,456` 帧，覆盖 3 个实例、多次场景切换及游戏内渲染精度 `0.5 → 0.2 → 0.5` 切换）：
    - `zc_vendor_gate vendor=0x1002 supported=1 need=0x10DE|0x1002 action=allow zc_req=on out_req=on backend=native async=0 inject=on inject_out=on reason=ok`；
    - 输出零拷贝：27/27（100%）采样行 `zc_out=1 zc_out_reason=ok`，`zc_out_fallback=0`；
    - 输入零拷贝：24/24（100%）`1920×1080` 采样行 `zc_in=1 zc_reason=ok`（首帧 `zc_in_cache=0`，后续 23/23 `zc_in_cache=1`；`zc_mark_of_input` 2→5→6→10→13）；切至 `0.2`（`768×432`，低于 `1280×720` 候选下限）时 3/3 正常回退 `zc_in=0 zc_reason=not_shared` 且 `zc_out=1` 仍生效，切回 `0.5`（`recreates=2`）后立刻恢复 `zc_in=1 zc_in_cache=1 zc_mark_of_input=13`；
    - 全程 0 `[ERROR]`，用户确认画面全程正常、无黑屏/花屏/闪烁；本局 `zc_mark` 累计至 `14 / 16`（未触发耗尽，但也印证频繁切场景/精度会推进静态预算）。
- **NVIDIA（2026-11-28，RTX 4070 SUPER）**：

- Stage 1（门禁前，3840x2160 全屏）：正向 `zc_mark` 命中 6 张、全部采样派发行 `zc_in=1`（首帧 `zc_in_cache=0`，之后 `=1`）；键 `0` 时纹理创建钩子根本不安装、行为与改动前一致；`async=1` 与 `Ffx12Backend=ngx` 两个负例均 `zc_in=0` 并回退原拷贝。四轮均无错误日志、画面正常。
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
  - **E2 实机（2026-12-04，RX 9070 XT，`Ffx12AsyncUpscale=0` + `Ffx12ComputeQueue=1` + `Ffx12ZeroCopy=1` + `Ffx12ZeroCopyOutput=1` + `upscale=debug`）**：经历登录→大世界与 `0.5 → 0.3 → 0.2 → 0.5` 精度切换，观测到活跃预算实时回收且恒等式 `zc_live + zc_reclaimed == zc_mark` 全程成立（`3+0=3` → 切场景 `5+1=6` → 切低精度 `2+4=6` 释放 3 张 → 切回 `0.5` 后 `5+4=9`）；25/25 条 1080p 采样行 `zc_in=1 zc_reason=ok`、30/30 条 `zc_out=1 zc_out_reason=ok`、0 条 `zc_budget_exhausted`、0 `[ERROR]`、画面无异常。

> 原可选修法（备查，已不采用）：① 收紧候选（`BindFlags` 精确等于 `RT|SRV`、排除已知中间 RT）；② dispatch 首次命中时记录“真实输入是第几号 mark”，据此判断 8 张够不够；③ 保留现判据，但把 `zc_budget_exhausted` 提升为可见告警，并在低频行里区分「候选已满」与「非候选」。

**未验证**：

- Intel（`0x8086`）与未识别厂商（`vendor=0`）：仍由厂商门禁 fail-closed 回退（键=1 等同键=0）；AMD RDNA2/RDNA3 等其它代际尚未逐代实测（已实测 RDNA4 / RX 9070 XT）。
- AMD 10 分钟以上长会话稳定性（当前 RX 9070 XT E2 覆盖 19,456 帧 / 3 实例 / 2 次精度重建，但时长约 1.5 分钟）。
- 交换链 `ResizeBuffers` / 窗口模式切换导致的输出尺寸变化路径仍未验证（游戏内渲染精度缩放触发的 `ensure_pool` 重建 `recreates=0→1→2` 已在 2026-12-04 RX 9070 XT E2 实测恢复正常）。
- 并发存活超过 16 张触发预算上限后的实机回退行为本身（E1 探针已验证第 17 张并发存活被拒并在回收后放行；实机因为活跃预算自动回收，常驻仅 2–5 张未触顶）。
- 性能收益：未做 PresentMon A/B，**不得**对外声称改善帧率。

**推进需要什么**：

1. **AMD 长跑与 RDNA2 实测**：在 RDNA2（默认同步模式）或 RDNA4 上以 `Ffx12ZeroCopy=1`、`Ffx12ZeroCopyOutput=1`、`Ffx12AsyncUpscale=0` 跑 10 分钟以上长会话，确认无画面异常与内存/句柄问题；若需放行 Intel（`0x8086`），须先完成 E1 探针 + E2 实机。
   - 失败/回退记录：2026-11-28 12:09 首次以门禁构建进入世界时游戏在 `ReShade64.dll`（RenoDX）崩溃一次（0xC0000005 @0x1311ce，Windows 事件日志 Application Error 12:09:30），随后同构建重跑 3 次均正常（正向 20 条 dispatch / 键=0 17 条 / 0x1002 与最终回归见下），判定为 ReShade/RenoDX 侧偶发、与门禁无因果证据；如再复现需按同样方式记录。
2. **性能**：用 `DX11FSRBRIDGE_DIAGNOSTICS=OFF` 发布构建（且关闭 `upscale=debug`）+ PresentMon 做键 `0`/`1` 三段 A/B，改善 <1% 就按规范写“未测出收益”。注意 PresentMon 需要管理员权限（非提权运行会以 `failed to start trace session: access denied` 退出）。
3. **默认开启决策**：活跃预算回收已落地，但跨厂商/长跑与 PresentMon A/B 仍待补齐；若后续决定默认开启，需同时将两键加进 `scripts/Deploy-Bridge.ps1` 的 `$configValues`（当前有意不加：该脚本每次部署都会覆盖 ini，会抹掉用户手改的 opt-in）。

**已修复（2026-11-28）：注入判据现在也看「后端会不会真的用它」**

原先的缺口：键=1 且 `Ffx12Backend=ngx` 或 `Ffx12AsyncUpscale=1` 时，桥仍会给候选纹理加 `0x802`，而后端永远不会用上它（`zero_copy_enabled()` 要求 native + 同步）⇒ 白占 VRAM 与共享句柄。

现在的做法：厂商门禁同一处再判一次「后端可注入」（`Ffx12Backend.h` 的 `zero_copy_injectable()`，只读启动期常量、**不取锁**，也不要求 D3D12 设备/队列就绪 —— 纹理创建远早于后端 init，要求就绪会恒 false），注入条件 = **厂商放行 && 后端可注入**（native 且 `Ffx12AsyncUpscale=0`）；只要综合结论是「不注入」，就同时 `set_zero_copy(false)` 关掉后端请求位，桥与后端口径一致。日志行扩展为：

```
zc_vendor_gate vendor=0x…. supported=0|1 need=0x10DE action=allow|deny zc_req=on|off \
               backend=native|ngx async=0|1 inject=on|off reason=ok|vendor|backend|async|multiple
```

读法：

- `action=` 只表示**厂商门禁**；`inject=` 是「门禁这一层会不会注入」的综合结论 ——**放行 ≠ 一定注入**：放行之后还要过尺寸/格式候选与预算闸门，那两步不进这一行；`reason=` 给不注入的**第一个**原因（优先级 vendor > backend > async，两个条件同时不满足时打 `multiple`）。
- `zc_req=` 是**门禁判定之前**的请求位快照（= ini 的 `Ffx12ZeroCopy`）。门禁关闭后会调 `set_zero_copy(false)`，若在关之后再读就永远打 `off`、看不出用户其实开了键；要看「现在真的生效吗」请看 `inject=` 与后续 `ffx12_dispatch` 的 `zc_in=` / `zc_reason=`。
- `Ffx12AsyncUpscale` **默认为 1**（部署脚本只给 RDNA2 写 0）⇒ NVIDIA + 键=1 + 默认配置下会打出 `inject=off reason=async`，**这是设计行为**：要实测零拷贝必须显式设 `Ffx12AsyncUpscale=0`。`Ffx12Backend=ngx` 同理（`reason=backend`）。
- 并发边界：门禁在**首个**键=1 的纹理创建时才判定（此时后端类型/异步模式已定，但同刻可能有别的线程也在建纹理）。判据是**在注入闸门处重新读一次结论**：读到「放行」才注入；读到「未判定」⇒ 按 fail-closed 跳过，并留一行 `zc_gate_loser_skip count=1 note=skipped-before-gate-decided`（每进程最多一行）；读到「拒绝」⇒ 静默跳过（每张纹理都如此，不记录）。该标记与「本次读到未判定、且因此没有注入」严格同源（结论已发布但本次读尚未可见也算此列）。`count=1` 只证明「出现过一次输家」，是字面标记**不是累计计数**（没有累加器，其它输家不再单独记录）。该判定点与候选/预算判定互斥（未定案时根本不进那段，小纹理也会被计入），所以「出现过输家」不代表漏掉一张颜色输入。
- **实测（2026-11-28 实机，RTX 4070 SUPER，同一构建四轮）**：native + 同步 + 键=1 ⇒ `action=allow zc_req=on backend=native async=0 inject=on reason=ok`、`zc_mark` 6 张、`zc_in=1` 17/17；ngx + 同步 + 键=1 ⇒ `backend=ngx async=0 inject=off reason=backend`、`zc_mark` **0 张**、`zc_in=0 zc_reason=off` 22/22；native + 异步 + 键=1 ⇒ `async=1 inject=off reason=async`、`zc_mark` **0 张**、`zc_in=0 reason=off` 20/20；键=0 ⇒ 门禁行 **0 条**、`patches=2`、`zc_mark` 0 张、`zc_in=0` 22/22。四轮均无本插件 ERROR（ngx 轮另有 25 条 `[ERROR] [upscale] ngx_*`，是该后端既有的日志口径 `log_ngx_error`，与本改动无关）。

**相关代码位置**：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `Config::ffx12_zero_copy`、`need_create_texture_hook()`、`zc_input_candidate()`、`hooked_create_texture_2d()`、注入门禁的 `k_zc_vendor_nvidia`/`g_adapter_vendor`/`g_zc_gate_state`（三态常量 `k_zc_gate_undecided`/`k_zc_gate_allow`/`k_zc_gate_deny`）/`g_zc_gate_loser_seen`/`zc_vendor_gate`/`zc_gate_loser_skip` 与 `record_adapter_info()`；`Dx11FsrBridge/Ffx12Backend.h` 的 `zero_copy_injectable()`/`zero_copy_requested()`；`Dx11FsrBridge/Ffx12Backend.cpp` 的 `ZcInput`、`set_zero_copy()`、`zero_copy_enabled()`、dispatch 决策块、`release_zc_inputs()`；`Dx11FsrBridge/Dx11FsrBridge.package.ini` 的 `Ffx12ZeroCopy`。

### 厂商门禁的扩展步骤（面向后续接手者，2026-11-28 补；2026-12-04 更新）

门禁**只有一处判据**：纹理创建钩子里的 `vendor_allowed = (gate_vendor == k_zc_vendor_nvidia || gate_vendor == k_zc_vendor_amd)`；结论写入粘滞三态 `g_zc_gate_state`（`undecided` / `allow` / `deny`），一次判定、本进程不再重判。要继续放行其它厂商（如 Intel `0x8086`），**只改那一处谓词并同步 `need=` 允许集合格式串**，不需要动其它任何地方。

**必须遵守的边界**（改动下面任一处都会让门禁失效或误伤别的键）：

1. 不要把这个条件塞进 `need_create_texture_hook()`：钩子安装早于适配器路由（此刻厂商未知 ⇒ 条件恒假 ⇒ 钩子永不安装），且该谓词还被纹理创建追踪与 LDR 终态两个诊断键共用。
2. 不要改判定时机：必须在厂商已落值、纹理创建时判定；`g_adapter_vendor == 0`（未知）时 fail-closed 是刻意行为，不是缺陷。
3. 不要改 `zero_copy_injectable()`：它判的是「后端类型 + 异步交叠」，与厂商正交。
4. 不要为放行而放宽 `zc_input_candidate()` / `zc_output_candidate()` 的尺寸/格式判据与张数/字节预算：那些决定「哪些纹理值得共享」，不是「本厂商能否共享」。

**放行后仍然可能不生效**：注入还要求 `Ffx12Backend=native` 且 `Ffx12AsyncUpscale=0`，否则日志给出 `reason=backend` / `reason=async`、`inject=off`。

**改代码之前必须先拿到目标厂商的证据链**（顺序不可颠倒）：

1. **E1 探针**：确认该驱动下「D3D11 创建时注入 `0x802` 的纹理」能被 D3D12 打开并按 typed SRV 正确读取（NVIDIA 上的实测口径：打开后 flags 含 `ALLOW_UNORDERED_ACCESS`、typed SRV 逐字节比对 `diff_bytes=0`）。失败形态是**黑屏/花屏而不是报错**，所以这一步不能只看返回值。
2. **E2 实机**：用放行后的构建按本节的观测口径跑（输入侧 `zc_mark` / `zc_first_hit` / 采样派发行的 `zc_in=1`；输出侧 `zc_out_mark` 与 `zc_out=1`），至少覆盖两次场景切换与 10 分钟以上连续运行。
3. **失败即回退**：若出现黑屏/花屏/崩溃，保留失败记录并把门禁改回单厂商（按仓库规范标注被证伪的结论，而不是删掉记录）。

**多厂商日志口径（2026-12-04 已落地）**：门禁日志行的 `need=` 已改为允许集合格式（当前 `need=0x10DE|0x1002`），后续再扩展厂商时同步追加至该集合即可。

**刻意不做的事**：目前**不**提供 ini 键或环境变量来关闭厂商门禁。理由：该路径的失败形态是黑屏，把开关暴露给用户等于把未验证组合的风险直接下放；实验者要验证，请改上面这一处谓词并自行构建（产物不随包分发）。
---

## 17. NGX 初始化前的能力拒绝（实验键 `NgxRefuseUnsupported`）：判定前提零样本，默认关

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段新增 `NgxRefuseUnsupported`（默认 `0`，实验键）。

- 键=`0`（默认）：`ensure_init` 与引入该键之前**行为等价**（只多两次 `bool` 判断与短路）—— 初始化前仍然查询 `NVSDK_NGX_D3D11_GetFeatureRequirements`，但只记日志、不参与任何判定。
- 键=`1`：若查询成功、且回答者是**真 NGX 运行时**（不是 OptiScaler 一类代理），且厂商答的能力位**精确等于**「GPU 架构不支持」（`4`）或「OS 版本低于最低要求」（`8`），则在该局**不执行** `Init_Ext`：打一条 `ngx_core init refused at=preinit reason=… raw=0x… min_arch=… min_os=… pci=… proxy=…`，置既有不可逆放手位（`g_release_all`）、按既有语义退避 5 s、返回失败 ⇒ 该局不创建超分实例，交回原生上采样（fail-open，不黑屏）。其余一切输入（代理在回答 / 查询失败 / 驱动版本不支持 / 该接口未生效 / feature 未实现 / 任意组合位与未知位）**一律照常初始化**。

判定本身是一个零依赖纯函数（`ngx_gate::decide()`），单测穷举钉死「实现 == 决策表」；判据常量与 SDK 枚举之间另有编译期 `static_assert` 绑定，SDK 枚举漂移会在编译期报错而不是静默错判。

**为什么默认关**：本功能的正确性依赖一条**零样本**前提 ——「厂商答「架构不支持 / OS 版本过低」⇒ `Init_Ext` 必然失败」。该前提在现有全部现场日志里从未出现（开发机只有一块 RTX 4070、一套 Windows，能力位恒为「支持」，触发条件无法制造），且本功能的价值只在「跳过那次注定失败的调用 + 提前给出可读原因」，属小收益。默认关有两个作用：① 不改变任何用户的现有行为（默认值 = 改动前行为）；② 保留**证伪通道** —— 若默认开，受影响机器将永不再产出「能力位 + 随后初始化是否成功」这一对现场读数，也就再也无法证伪该前提。

**未验证 / 待办**：

1. **反向命题零样本**：没有任何现场读数证明「厂商答不支持 ⇒ `Init_Ext` 失败」。需要一条真实日志：能力位为 `4` 或 `8`，且同一局随后出现 `ngx_core init ok=0`。
2. **矛盾样本会直接否证本功能**：若出现「能力位为 `4` 或 `8`，但同一局 `Init_Ext` 成功（`ngx_core init ok=1`）」，说明厂商答案与真实可用性不一致 ⇒ 应回滚本功能，只保留「初始化前查询并记日志」的观测部分。
3. **默认值翻转为 `1` 的前置条件**：至少拿到第 1 条所述样本一例之后，才能由另一次改动把默认值改为 `1`（届时应重新走独立审核）。
4. **驱动版本位（`2`）本批不拒绝**：属已知未覆盖项，不是遗漏 —— 拒绝它需要另一条同样零样本的前提。
5. **触发方向在本机不可验证**：开发机无法制造「架构不支持 / OS 版本过低」的现场，因此只做到「穷举单测 + 合成触发验证 fail-open + 默认关闭」。合成触发（临时改判据强制拒绝、跑一局确认画面不黑、随后回滚）已执行，见下方「已实测」。
6. **拒绝后的 fail-open 路径日志风暴（2026-12-04 已加计数闸门）**：合成触发那一局里，因为放手位被置位，每帧都走「NGX 整体放手 ⇒ `ffx12::dispatch` 返回失败 ⇒ 游戏自身渲染接管」的既有路径，原先无闸门产出约 2.2 万条 `ffx12_result rc=DISPATCH_FAILED`（INFO）。2026-12-04 已在 `Dx11FsrBridge.cpp` 的 `invalidate_direct_attempt()` 中为该行补上与 `ffx12_failed` 同口径的计数闸门（前 8 次 + 每 256 次打印一次，附 `count=` 累计失效计数），消除每帧 INFO 刷屏与字符串构造开销（注：该分支仅在失败路径触发，尚待下次故障/合成触发会话实机复验）。
7. **部署脚本例外**：`scripts/Deploy-Bridge.ps1` 的 `$configValues` **有意不包含**本键（与 `NgxZeroCopy` 同理由：该脚本每次部署覆盖 ini，加进去会把用户手改的 opt-in 重置回默认，从而掐断上述证伪通道）。当前生效的同步点为 `load_config`、`Dx11FsrBridge.package.ini`、提交信息、本条目。

**已实测（2026-11-29，RTX 4070 SUPER，`Ffx12Backend=ngx`，发布构建 + `NgxLogLevel=1`，单局单变量）**：

- **键=`1` 且真 NGX 回答**（`proxy=0`，`entry=…\_nvngx.dll`，`raw=0x0`）：`ngx_core feature_req` 1 条 → `ngx_core gate armed at=preinit enable=1` 1 条 → **`init refused` 0 条** → `ngx_core init ok=1 available=1`。即「厂商答支持」时判据正确放行。
- **键=`1` 且代理在回答**（`proxy=1`，`entry=…\OptiScaler\OptiScaler.dll`，硬件字段与上一局相同但 `min_arch=0`、`min_os` 为代理自报值）：`gate armed` 1 条 → `init refused` 0 条 → `init ok=1`。即代理的答案不参与判定。
- **键=`0`**（同 `proxy=0` 条件）：`feature_req` 1 条、**`gate armed` 0 条**、`init refused` 0 条、`init ok=1`。即键=0 时判定块整体不进入，行为与引入本键之前一致。
- **合成触发**（临时在决策层加「`proxy==0 && ok==1` 即拒绝」的编译期开关，独立构建目录，源码与交付物不含该开关；跑一局后回滚）：`gate armed` 1 条、`init refused` **恰 1 条**、`ngx_core init ok=` **0 条**（未走到 `Init_Ext`）、`all_black` 0、崩溃事件（Application 1000/1001/1002/1026）0 条、游戏连续运行 2 分 38 秒且画面正常渲染（截图在案）。即「拒绝动作 fail-open、不黑屏、拒绝行恰好一条」。这一局 `raw` 仍是真值 `0x0`，故 `reason=` 落到兜底串 `not_eligible` —— 决策层的兜底串就是为这种「判据之外的拒绝」准备的，不是缺陷。
- 上述四局的 `ngx_core feature_req` 观测行（初始化前的既有取证行）均**恰好 1 条**，未因本功能而增删。

**相关代码位置**：`Dx11FsrBridge/NgxFeatureGate.h`（决策表与原因串，纯函数，零依赖）、`Dx11FsrBridge/NgxFeatureGateTest.cpp`（穷举单测）、`Dx11FsrBridge/NgxBackend.cpp` 的 `ensure_init()` 第 5c 步与 `set_refuse_unsupported()`、`Dx11FsrBridge/NgxBackend.h`、`Dx11FsrBridge/Dx11FsrBridge.cpp` 的 `load_config()` 内本键读取点、`Dx11FsrBridge/Dx11FsrBridge.package.ini`。

---

## 18. `Ffx12ComputeQueue`（D3D12 异步计算队列，实验键，默认 `0`）：仅在 RX 9070 XT 实测，跨厂商与正式帧率 A/B 待补

**现状**：`Dx11FsrBridge.ini` 的 `[Dx11FsrBridge]` 段新增实验键 `Ffx12ComputeQueue`（默认 `0`）。

- 键=`0`（默认）：继续使用 `D3D12_COMMAND_LIST_TYPE_DIRECT`，行为与改动前一致；启动横幅打印 `queue=direct`。
- 键=`1`：在 `Ffx12Backend.cpp` 的 `init_locked()` 中尝试以 `D3D12_COMMAND_LIST_TYPE_COMPUTE` 创建队列与 3 槽命令环（创建失败时自动回退 `DIRECT`）；启动横幅打印 `queue=compute`（回退时为 `queue=direct`）。`dispatch_gpu_shared` 内的资源屏障全部为 `COMMON <-> NON_PIXEL_SHADER_RESOURCE / UNORDERED_ACCESS`，与 `COMPUTE` 队列契约兼容。
- **部署脚本例外**：`scripts/Deploy-Bridge.ps1` 的 `$configValues` **有意不包含**本键（与 `Ffx12ZeroCopy` / `NgxRefuseUnsupported` 同理，避免部署覆盖用户手改的 opt-in）。

**已实测（2026-12-04，AMD Radeon RX 9070 XT，`0x1002` / `0x7550`）**：

- **E1 离线探针**（实包 `amd_fidelityfx_upscaler_dx12.dll`）：
  - D3D12 Debug Layer 校验：`4.1.2` / `3.1.6` / `2.3.4` 三版本在 `COMPUTE` 队列上均 `init=1 rc=0`、`errors=0 warnings=0`；FSR 4.1.2 4K 输出与 `DIRECT` 逐像素完全一致（`diff_pixels=0`、`max_ch_diff=0`）。
  - 交叠基准（`/O2`，无 Debug Layer，A/B/B/A）：同步无交叠时 `COMPUTE` 略慢约 70–80 µs（GPU `1264.2 µs` vs `1186.1 µs`）⇒ **仅建议配合 `Ffx12AsyncUpscale=1` 使用**；异步模式下与 `0.733 ms` D3D11 4K alpha-blend ROP/UI 负载并行时，`DIRECT` 几乎串行（`2.010–2.026 ms`），`COMPUTE` 经硬件 ACE 并行降至 `1.874–1.884 ms`（`−0.136 ms/帧`，`−6.8%`）；与 100% 占满 CU/TMU 的重度像素着色器并行时两者持平（差 0.4–0.7%）。
- **E2 实机**（发布构建 + `Ffx12AsyncUpscale=1` + `Ffx12ComputeQueue=1` + `level=INFO`）：启动横幅命中 `FFX : FSR4.1.2  [OK]  queue=compute`，连续运行 `17,408` 帧（2 个实例、登录→大世界切换）、`ffx_rc=0`、0 `[ERROR]`，用户确认画面全程正常、无异常。

**未验证 / 待办**：

1. **跨厂商与多代 GPU 兼容性**：NVIDIA、Intel Arc 及 AMD RDNA2/RDNA3 尚未实测 `COMPUTE` 队列上的 FFX 派发稳定性与驱动开销（故默认保持 `0`）。
2. **与 OptiScaler / OptiFG 共存**：尚未在加载 OptiScaler / OptiFG 的组合下实测 `Ffx12ComputeQueue=1`。
3. **正式性能 A/B**：尚缺同场景无诊断构建 + PresentMon 的 `Ffx12ComputeQueue=0` vs `1` 三段 A/B 数据；在补齐跨厂商兼容性与 PresentMon A/B 之前不将默认值改为 `1`。

**相关代码位置**：`Dx11FsrBridge/Ffx12Backend.h`（`set_compute_queue` / `queue_type_name`）、`Dx11FsrBridge/Ffx12Backend.cpp`（`g_compute_queue`、`g_queue_type_name`、`init_locked` 队列与命令环创建、`shutdown` / `recover_device_removed_locked` 复位）、`Dx11FsrBridge/Dx11FsrBridge.cpp`（`load_config` 读取点与 `log_focus_block` 横幅）、`Dx11FsrBridge/Dx11FsrBridge.package.ini`。

---

> 本文用 E0–E3 标注证据强度：E0 静态阅读 / E1 离线可复现实验 / E2 实机运行日志 / E3 玩家侧反馈。

## 24. 纯决策层的壳侧接线无法被纯函数矩阵检验，只能靠整块文本账本

**现状**

- 判据搬进 header-only 纯函数之后，纯函数矩阵覆盖的是「输入取值组合」；下面四类事情它**一次也覆盖不到**：
  ① 哪个事实喂进哪个字段（wiring）；② 该事实在什么条件下被读、读几次；③ 一段事实采集相对某个调用的**前后位置**；
  ④ 纯函数返回的枚举被分派到哪个分支、写哪条日志。
- 在本仓库已搬迁的判据上（HDR 四级判定、`flags_input_bits`、重试判据、`instance_reuse`、零拷贝两级门控），
  用**同长度文本变异**逐类实测过：上述四类改动**全部可以让纯函数矩阵与全部形状判据保持全绿**。
  已实测到的危险改法包括：白名单语义整体取反（`is_retry_eligible_rc`）、把分派 `switch` 用一句提前 `return true`
  整体旁路（实例永不创建或永不重建）、把两次 D3D 设备查询提到空指针闸门之前（空纹理解引用）、
  把一个 `case` 的 `break` 改成 `return true`。
- **现有对策（已落地）**：`NgxDecisionsTest` 的副作用账本（`--ledger`）按**整块子串**（多行、`count=1`）钉住站点，
  每块包含「事实来源行 + 读取条件 + 必须相邻的分派/日志行」；`--selfcheck` 配了一组常驻**对抗变异**，
  证明这些块在改坏时会红（改坏不红即视为判据失效）。
- **净数式条目不足**：只统计某个 token 出现次数的条目，对「顺序调换」「条件整块删除」「同长度取反」三类都不敏感，
  在本仓库实测**拦不住**上述四类改动。

**影响**

- 纯层矩阵全绿很容易被误读成「这次搬运是安全的」；实际四类接线错误一条都不会被它发现，
  而其中至少两类（分派被旁路、采集顺序被提前）会直接导致崩溃或功能永久失效。
- 若后续阶段按「纯函数矩阵 = 判据」的思路验收，会把「已覆盖」与「未覆盖」混为一谈。

**推进需要**

- 以后每次把判据搬进纯层，**必须同时**交付两样：① 覆盖「事实来源 → 传递 → 分派」的**整块站点条目**
  （`count=1`、多行子串、含读取条件与相邻分派）；② 至少一条**对抗变异**，并实测「恰好红这一条」。
  缺任一条，该次搬运视为**未完成**（与本仓库既有口径「新增判据不测不算」同源）。
- 账本条目的子串要包含「决定性那一行 + 它必须相邻的分派/日志行」；只钉赋值行会漏掉位置关系。
- 纯函数返回值的分派映射（`case` 标签 ↔ 壳侧动作/日志）建议单独成一条整块条目，不要与事实采集块合并。

**已知残留（有意的取舍）**

- 整块文本判据对空白/缩进敏感：被钉块内的正当注释、对齐调整都会误红。这是有意选择「宁可误红，不可漏红」，
  代价是维护成本 —— 改动这些块时必须同步改子串，且改完要再跑一次对抗变异确认仍然「恰好红这一条」。
- **账本条目的 `old_span` 行号没有机械校验**：条目里的 `@ <提交>:<行号>` 只作为报错/成功消息的字段
  （`cand=… old_span="…" stmt=…`）输出，**不参与任何比对** —— 独立审核实测：把某条 `old_span` 的中文描述整段
  换成占位串、另编一个变体可执行文件，再跑**未变异**的源码，账本 44 条仍全绿。风险是源码演进后行号漂移无人发现：
  维护者按它定位会找错地方，对外报告若引用这些行号会给出错误位置。**当前决定不做机械校验** ——
  「取该行号处前 N 字符、断言与 `stmt` 首行一致」这类自检在源码一改行号时就会误红，收益/成本不划算；
  引用这些行号时必须当成「写作时点的线索」，定位以符号名 + `stmt` 子串为准。
- **`stmt` 以实字符开头的条目不受行首锚定保护**（行首锚定落地后剩下的洞）：49 条账本条目里有 **26 条**
  `stmt` 以实字符开头（如 `zc_texture_ok(`、`*src = ngx_decide::hdr_source_name(`；按源码逐条统计），
  这类子串本来就出现在行内、匹配起点无法在缩进空白里滑动，行首锚定对它不适用 ⇒ 把**块首行缩进 +4**
  仍然全绿（提交方已实测复现）。**决定接受，理由**：① 单纯改缩进在 C++ 里**语义惰性**（缩进不参与语法结构）；
  ② 「把语句移入/移出一个 `if` / `for` 块」**只有在该语句是同一条目里首次出现的那一处、且前移跨过邻居时**，
  才会被账本的「相对顺序未倒退」判据抓住（实测：把首个赋值提前 ⇒ 红）。**非首次出现**的搬移仍不覆盖
  （可复现反例见本文第 26 节）；**只改写守卫条件**（如 `if (mode == 1)` → `if (true)`）在本批后**部分**覆盖 ——
  `4354` / `6588` / `6180` 三处已钉住（改这三处各 **1 条红**，实测见第 26 节），其余控制语句仍不覆盖
  （本批前实测：账本 41/41 绿、决策矩阵 203/0、形状守卫 19/0）。
  ③ 因此「只改首行缩进、不动其它任何字符」这个自由度，能放过的最坏情况就是**不改变语义的排版**。
  若日后仍要机械化，可对这类子串改用「符号 + 前后实字符」锚定，代价是误红率上升（当前不做）。

**相关代码位置**

- `Dx11FsrBridge/NgxDecisions.h`：纯函数与事实结构体（各判据的输入域定义）。
- `Dx11FsrBridge/NgxDecisionsTest.cpp`：`--ledger` 的账本条目集合、`--selfcheck` 的变异集、`check_reuse_domain_pin()` 等出口可达性检查。
- `Dx11FsrBridge/NgxBackend.cpp`：壳侧事实采集点与分派点（账本子串真正钉住的对象）。

---

## 25. `instance_reuse` 的出口分布极不均衡，且纯函数矩阵不断言壳侧动作

**现状**

- `ngx_decide::instance_reuse` 返回四个值：同 key（`SameKey`）、跨 key 复用（`CrossReuse`）、
  跨 key 但资源无效（`CrossReuseSkipResources`）、重建（`Rebuild`）。
- 壳侧事实域按 `2×2×2×4×2×5` 共 **320 格**穷举，四个出口分别落在 **80 / 1 / 9 / 230** 格；
  测试自带的 28 例矩阵（22 行覆盖表 + 6 例定向）里是 **6 / 1 / 2 / 19**（顺序同上）。
- 也就是说：「跨 key 复用」全库只有 **1 格**可达，「跨 key 但资源无效」只有 **9 格**；
  22 行覆盖表自身一格都到不了这两个出口，它们完全由 6 例定向用例见证（测试里有机械断言要求覆盖表到不了它们）。

**影响**

- 「跨 key 复用」只有 1 格可达 ⇒ 覆盖表里几乎不可见，任何对 `ReuseFacts` 字段语义或读取顺序的改动都可能不被察觉；
  该出口当前只有「定向用例 + 账本条目」两道保险。
- 矩阵只断言**纯层返回值**，不断言**壳侧动作**：因此「两个 `case` 标签互换」「某个 `case` 的 `break` 改成 `return true`」
  「`switch` 之后补一句提前 `return`」这类改动，矩阵**永远看不见**。壳侧分派目前只由副作用账本的整块条目负责
  （见本文第 24 节），一旦账本漏了对应块，该 `case` 等于裸奔。

**推进需要**

- 若要提高出口覆盖，需要为正/负出口各补定向用例，尤其是「跨 key 复用成立」与「资源无效」两族：
  每族至少一条「唯一可行元组」用例，并在注释里写明它见证的是哪个出口。
- 把「**出口可达性**」明确写成验收指标之一：每个出口至少 1 格，且要能指出是哪一例到过它（本节的 320 格穷举与出口分布断言就是这条指标的落地形态）。
- 以后新增出口时，必须同批补它的「唯一可行元组」定向例与壳侧动作整块账本条目；只加枚举值视为未完成。

**相关代码位置**

- `Dx11FsrBridge/NgxDecisions.h`：`instance_reuse()`、`ReuseAction` 枚举、`ReuseFacts` 字段定义。
- `Dx11FsrBridge/NgxDecisionsTest.cpp`：`kReuseRows`（22 行覆盖表）、`kReuseDirected`（6 例定向）、
  `compare_reuse_matrix()`、`check_reuse_domain_pin()`（320 格穷举与出口分布断言）。
- `Dx11FsrBridge/NgxBackend.cpp`：`ensure_instance()` 的复用 `switch` 与各分支的壳侧动作。

---

## 26. 副作用账本的守卫条件行覆盖现状（非首次出现的语句搬移仍不覆盖）

**现状**

- 账本条目钉的是**语句文本**（含块内换行与缩进）；**绝大多数不钉** `if` / `for` 的**守卫表达式行**，
  也**不区分**同一语句的第 N 次出现。本批钉住 3 处守卫：`NgxBackend.cpp:4354`（守卫行 + `{` + 块首两条语句，
  四行连续整块）、`:6588`（守卫行 + `{`，以 `om_guard.restore();` 为唯一锚）、`:6180`（守卫行 + `{`；
  块首语句在 8 行注释（剥注释后是空白行）之后，与守卫不连续，该语句只由另一条以**实字符开头**的子串钉住，
  **不做行首锚定**）⇒ 该处的残余**已实测的有三种**（编号按本批后 44 条口径，E-6180 是第 37 条、`now_key` 条目是第 38 条）：
  ① **仅首行**改缩进（`6190` 的 8→4）⇒ 0 findings；**整块三行一起**改缩进 ⇒ 1 条 count 红（第 38 条）；
  ② **不跨相邻条目**的块内搬移（如挪到紧跟 `{` 之后）⇒ 0 findings；跨过第 39 条首现（`6199`）⇒ 1 条 order 红（`order=39`）；
  ③ 把块内**注释行**换成新语句（行数不变）⇒ 0 findings（实测：把 `6183` 的注释行换成 `if (inst.rh == 0u) inst.feature = nullptr;`）。
  而「**移出块**」**一定红**：移到守卫之前 ⇒ order 红（`order=38`，`cur=6180 < prev=6183`）；移到块之后 ⇒ `order=39` 红。
- 2026-12-05 补一条：**零拷贝输出方向回写**那一处（`dispatch_step_eval` 里被 `if (!inst.zc_out_ok)` 守卫的 `ctx->CopyResource(in.output_target, inst.output.Get());`）
  已把账本子串改成**以 8 空格开头** ⇒ 强制行首锚定 ⇒ 把它整行挪出守卫块（缩进从 8 变 4）**现在会红**，并附精确成因文案（「该语句的行首缩进被减小（变浅）」），自证变异 `A-6-M11` 守住。
  ⚠️ **这不改变本节的总体结论**：同一形态在别处仍存在（如上文 `:6180` 那一处的块内语句就是「以实字符开头的子串」钉的、不做行首锚定），
  本节描述的「非首次出现的语句搬移仍完全不覆盖」与「块内注释行换成新语句仍 0 findings」都仍然成立。
- `6588` 那个守卫块：**块内 `++inst.eval_fail_total;` 已入账**（2026-12-05，钉 8 空格缩进 ⇒ 移出块会红，自证变异 `A-6-M12`）；
  其嵌套 `if (!device_removed && !zc_frame)` 里的 `++inst.eval_fail_streak;` **也已入账**（2026-12-05，钉 12 空格缩进 ⇒
  挪出该嵌套 if 会红，自证变异 `A-6-M13`），**块内其余语句仍未入账** —— 把别的块内语句搬走（保持行数不变）仍无判据；
  **整行删除**则行数变 6872、先被 `L1-load` 拦下（那是另一回事）。
- **非首次出现的语句搬移仍完全不覆盖**（可复现反例见下）。
- 条件结构只能被**间接**覆盖：同一条目的「相对顺序未倒退」（按首次命中位置升序）与块内文本；
  一旦改动既不移动**首次**出现、也不改语句文本，现存判据全绿。

**实测（可复现口径）**

- 守卫恒真化：把 `NgxBackend.cpp:4354` 的 `if (rr != NVSDK_NGX_Result_Success)` 改成 `if (true)`（行数不变）——
  **本批前**：账本 41 条全绿、0 红（决策矩阵 203/0、形状守卫 19/0）；**本批后**：恰好 **1 条红**（`expected=1 actual=0`，文案含守卫原文）。
  `6588` / `6180` 两处同理，本批后各 1 条红。
- 非首次出现的语句搬移（**本批未修，仍全绿**）：把 `NgxBackend.cpp:4236` 的 `inst.feature_create_failed = true;`
  （该语句的**非首次**出现：首次在 4195）移出 `if (!missing.empty())` 块，挪到 `4244` 的 `}` 之后 —— 行数仍 6871，
  账本 44 条**全绿、0 红**。
- 首个语句前移（**红**）：把 `NgxBackend.cpp:4136-4141` 的 `log_ngx_error(L"ngx_core create_feature key_fail rw=%u ...`
  六行整块上移到 `4127` 的 `inst.feature_fail_key       = key;` 之前（**行数不变**）⇒ 条目 22 的首现 4136 → **4127**、
  早于条目 21（移动后首现 **4133**）⇒ **相对顺序倒退**，**恰好 1 条 order 红**。

**影响**

- 守卫被删 / 被恒真化、非首处语句被移出条件块，都是**会改变行为**的改动 —— 本批钉住的 `4354` / `6588` / `6180`
  三处已能自动抓到，**其余守卫仍只能靠人读 diff 发现**；判据全绿会被误读成「这次改动没碰判据覆盖的东西」。

**推进需要**

- 短期（已审计过的站点）：**已落地** —— `4354` 整块（E-4354）、`6180` 与 `6588` 只到「守卫行 + `{`」（E-6180 / E-6588）。
- 长期：把「守卫表达式」纳入条目形态，或让账本支持**结构锚**（钉住 `if` 行与其后继块的相对关系）。**前置条件清单**：
  ① `NgxBackend.cpp` 全文控制语句 **326** 条（带花括号 **168** / 无花括号 **158**（`if` 152 / `for` 5 / `while` 1）/ 条件跨行 **13** 行：
  1271 / 1385 / 2306 / 2335 / 3594 / 3885 / 5406 / 5410 / 5414 / 5418 / 5434 / 6035 / 6205）；
  ② 账本命中处的 **5 条控制语句守卫**及各自管辖条目（**按本批后 44 条口径**）：
  `3160`（条目 2）、`4354`（24、25）、`4379`（25）、`4840`（31–34）、`6180`（38–43）；
  ③ 同行写法 `if (x) stmt;` 包住「`stmt` 以实字符开头」的 27 条之一时**不改行数**、仍可能全绿 —— 这也是残余。
- 本条与本文第 24 节是同一主题的两个层次，**不要合并**。

**相关代码位置**

- `Dx11FsrBridge/NgxDecisionsTest.cpp`：`kSideEffects` 的条目结构（`stmt` / `old_span` / `count` / `criteria`）与 `evaluate_side_effects()`。
- `Dx11FsrBridge/NgxBackend.cpp`：`resolve_is_hdr()` 是唯一判定点（原 `resolve_is_hdr()` 与 `set_hdr()`
  各一处的 `g_hdr` 回写已于 2026-12-05 随死状态清理删除）；判定读数走 `ngx_decide::hdr_value()`。

---

## 27. 跨 key 复用被跳过时的那条日志分支，从未在真实运行里出现过

**现状**

`NgxCrossKeyReuse` 缺省为开（ini 里 `=1`）。开了之后，`instance_key` 变化时有一条降级分支：几何尺寸没变、但 feature 或资源池不可用 ⇒ **不重建、也不复用**，打一条

```text
ngx_inst reuse skip reason=resources_invalid feature=%d pool=%d from=0x%llX to=0x%llX
```

然后走与「关掉跨 key 复用」完全相同的重建路径。

该行在以下样本里的命中数**全部为 0**：2026-11-30 真机回归验收的 5 次运行（含一次 `NgxLogLevel=3` 的 debug 级运行）、同一台机器上上一版本的运行日志、仓库内 7 份历史 `Dx11FsrBridge.log` 样本。

**影响**

- 这条分支的运行时契约（日志字段是否齐全、`feature`/`pool` 两个标志位的取值是否与真实资源状态一致、限频槽是否只影响它自己）**没有任何实测证据**，只有代码阅读与形状守卫（`NgxShapeGuardTest` 里有一条 `{"ngx_inst reuse skip reason=", 1}` 断言该字符串存在）。
- 真机上这一路是否按设计工作，现阶段**属于「未验证」，不属于「已验证」**。
- 风险不在崩溃（这条路径与「关掉跨 key 复用」的路径相同，最坏退回引入该键之前的性能），而在于：资源真出问题时，本该用它定位的人**会看到什么**，目前没人实测过。

**推进需要什么**

1. 构造场景：让 `instance_key` 变化而几何尺寸不变、同时 `feature` 或资源池不可用。可行手段是运行中切换画质档位或触发资源池重建（例如切分辨率再切回来、或 `release_all` 之后立刻换 key），观察该行是否出现；
2. 若构造不出来，就应明确写下「这条路径在当前版本不可达或极难达成」，并让形状守卫的断言不承担「行为已验证」的含义；
3. 无论哪种结果，都要回答：`feature=%d pool=%d` 两个标志位与实际资源状态是否同源（避免「日志说 pool=1，实际池里少一张纹理」）。

**相关代码位置**

- `Dx11FsrBridge/NgxBackend.cpp`：`instance_reuse()` 的 `ReuseAction::CrossReuseSkipResources` 分支（该日志行的唯一出处），以及同函数上方 `ReuseFacts` 的 `feature_ok` / `pool_ok` 取值处；
- `Dx11FsrBridge/NgxDecisions.h`：`ReuseFacts` 结构与 `instance_reuse()` 的纯函数实现（`cross_key_enabled` / `geom_equal` / `feature_ok` / `pool_ok` 四个输入决定该出口）；
- `Dx11FsrBridge/NgxShapeGuardTest.cpp`：该日志字符串的形状断言（存在性检查，不含行为语义）；
- `Dx11FsrBridge/NgxBackend.cpp` 的 `g_cross_key_reuse`（缺省 `true`）与 `Dx11FsrBridge/Dx11FsrBridge.cpp` 里 `NgxCrossKeyReuse` 的读取处（缺省 1）。

---

## 28. NGX 归还之后「已释放资源没有被再次使用」仍无运行时证据

**现状**

`NgxBackend` 在 `should_release_all()` 为真时（全局放手，或参数袋粘滞位已置位）会在同一步归还 feature 句柄与资源池，并由形状守卫的 T-13 钉住其唯一性、位置与一次性前提（下文 `T-nn` 均指 `Dx11FsrBridge/NgxShapeGuardTest.cpp` 里的 `check_tnn` 检查项，编号可在该文件里直接 grep）。

归还动作本身现在**有**运行时证据：`dispatch` 的放手块在 `destroy_instance()` 之后打一行带计数闸门的 `ngx_core let_go destroy_called=1 inst=… had_feature=N had_pool=N`（一次 DLL 装载内至多一行）；诊断构建可用编译期宏 `DX11FSRBRIDGE_FORCE_NGX_RELEASE`（`option` 默认 OFF，发布构建的 `DEFINES` 里不存在该宏）在 `ensure_init` 成功尾部置位 `g_release_all`，从而在同一次会话里**必然**走到放手分支。

但「**释放之后没人再用那块资源**」仍然只有**静态**证据：T-13 的唯一性 + 单实例无 map/LRU + `destroy_instance()` 幂等。实机会话能证明的是「放手后 NGX 不再被介入」（放手后 `ngx_in jitter=` / `ngx_out copy out=` / `ngx_core eval ok=` / `ngx_inst switch` 全为 0，无崩溃、无花屏），**不**能证明「假如有别的路径去用已释放对象会怎样」。

**影响**

形状判据能拦住「归还被删 / 被移出块 / 一次性前提丢失」，运行时日志能拦住「归还没执行」，但都拦不住「归还本身有缺陷」（例如某条罕见路径在释放后又取用 feature 句柄或资源池）。该分支在正常对局里的触发条件是 `CreateFeature` 或建池失败、init 失败、以及厂商参数袋调用命中结构化异常；正常通关的对局一次都走不到。

**推进需要什么**

一次**真故障注入**的实机会话 —— 需要一个能让参数袋守卫命中的注入手段（例如让某个 `set_u32` / `set_tex` 包装收到越界指针），由此在放手之后仍继续驱动 NGX 调用，按「置位 → 下一帧归还 → 释放后仍被调用时不崩溃 / 不花屏」判读。当前没有该注入手段。

**相关代码位置**

- `Dx11FsrBridge/NgxBackend.cpp` 的 `should_release_all()`、`dispatch` 的全局放手早退步（`if (should_release_all())` 内的 `if (!g_let_go_released)` 块）与 `ensure_init` 尾部；粘滞位定义在 `Dx11FsrBridge/NgxParamGuard.h`；日志标记表在 `Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `kLogMarkers`；诊断开关在 `Dx11FsrBridge/CMakeLists.txt` 的 `DX11FSRBRIDGE_FORCE_NGX_RELEASE`。

---

## 29. NGX 参数袋的表项化：Set 侧 39 处已全部由表项取名，读取侧 7 处已迁，剩 6 处非表名读取（文本判据面收敛于 T-15 / T-16 / T-16 腿 i）

**现状**

- `Dx11FsrBridge/NgxParamSpec.h`（提交 `7cd0f50` 从 `NgxParamGuard.h` 拆出，并由 `NgxParamGuard.h` 包含）里定义了 `enum class ParamKind : unsigned char { unknown, u32, i32, f32, tex }`、`struct ParamSpec { const char *name; ParamKind kind; }`、**28 条** `inline constexpr ParamSpec kParamXxx{...}` 表项（名字 → kind 的编译期唯一表）与 `kind_value_t`；`Dx11FsrBridge/NgxParamGuard.h` 保留 `template <ParamSpec Spec, typename T> set_typed(NVSDK_NGX_Parameter *, T, NgxGuardResult *)` 与 `get_typed` / `Setter<K>` / `Getter<K>`：前者用 `static_assert` 钉住「表项 kind 不是 `unknown`」与「值类型等于 `kind_value_t<Spec.kind>`」，再经 `Setter<Spec.kind>::fn` 转发到裸 setter。
- `Dx11FsrBridge/NgxBackend.cpp` 的 `apply_render_preset` 里 **6 处** Set 改成了 `set_typed<ngxguard::kParamPreset...>(...)`（`kParamPresetDLAA` / `kParamPresetQuality` / `kParamPresetBalanced` / `kParamPresetPerformance` / `kParamPresetUltraPerformance` / `kParamPresetUltraQuality`）；同文件的 `create_feature` 与 `dispatch` 的**非 tex 20 处已全部迁移**到 `set_typed`（2026-12-03，见本节后续条目）；**tex 9 处**（`create_feature` 4 处 + `dispatch` 5 处，后者含 reactive mask）已于 2026-12-05 迁到同文件的模板外壳 `set_tex<表项>` —— 形参仍是 `ID3D11Texture2D *`（比 `set_typed<tex>` 的 `ID3D11Resource *` 更严格，迁过去不放宽），参数名与 kind 只来自表项，外壳以 `static_assert(Spec.kind == ParamKind::tex, ...)` 钉住 tex 侧 kind。
- 28 条表项的名字**全部**由表项取名：**23 个名字**（含 6 个 preset）的写入点走 `set_typed<表项>`，**5 个 tex 名字**（合计 9 个写入点）走同文件的 `set_tex<表项>`；调用点上已无 `NVSDK_NGX_Parameter_*` 宏**字面**写点（`query_dlss_optimal_range` 的 4 处与 tex 9 处均已于 2026-12-05 迁完）。「表项集合与调用点集合双向相等」由形状守卫的 **T-15**（`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `check_t15`）维护：它把两侧各解析成一个 `名字|kind` 集合（`table_pairs` / `code_pairs`），两个方向各判一次「表里有、代码里没有」与「代码里有、表里没有」，并以 `code_matches` 为 0 做 fail-closed。这是**文本判据，不是编译期保证**。
- 编译期守「任意 `set_typed<Spec>` 调用点：模板实参的 kind 与值类型一致」与「表项 kind ≠ `unknown`」；同 kind 互换（例如两个 i32 预设名写反）编译期与 T-15 的集合相等都看不出来 —— T-15 另有一条语义通道（typed 调用行下一条非空行若是 `NGX_VT_GUARD_LOG(<宏>, ...)`，该宏必须等于表项宏），它只在该日志行原地不动时把互换变红；调用行与日志行整体互换仍绿。tex 侧同形：`set_tex<表项>` 也纳入这条语义通道，并有 `tex_logs==9` 的覆盖闸门（9 条日志整批消失会红）。
- 「生成（`Dx11FsrBridge/NgxParamMap.h` 的 `CreateFeatureInputKey` 字段与 `same_feature_input_key` 比较链）」「取值（`Dx11FsrBridge/NgxBackend.cpp` 的 `make_feature_input_key_from` 逐字段填值）」「回读校验（同文件 `diag_check_create_params` 的 5 个 Get：`Width` / `Height` / `OutWidth` / `OutHeight` 经 `get_typed` 转发到 `get_u32`，`PerfQualityValue` 经 `get_typed` 转发到 `get_i32`）」三处仍是各自维护的名字清单、彼此没有统一（字段集合本身的一致性已由形状守卫的 T-6 互校，但清单仍是几份手抄）：生成 / 取值两处与 28 条表项没有编译期或文本联系，回读校验的 5 处已改走 `get_typed`（见下）；~~读取侧没有任何 typed 包装~~ **已订正（2026-12-03）**：`get_typed<Spec>` + `Getter<K>` 已落地，`diag_check_create_params` 的 5 处回读已迁移；`Dx11FsrBridge/NgxBackend.cpp` 里**真实调用 7 处**（`diag_check_create_params` 5 处 + `query_dlss_optimal_range` 2 处）；其余出现是 `NgxParamGuard.h` 的定义与模板、测试与本文档里的提及 —— 这里**不写全仓行数/次数**：它每改一次文档就会变，历史上已因此过期两次。

**影响**

- 新增或改名一个 NGX 参数仍需改 4 处（生成 / 取值 / Set / 回读校验），漏一处编译器发现不了：写错 kind 在**任意** `set_typed` 调用点都被 `static_assert` 拦住；生成侧清单仍无编译期保护（填值链路已由 T-6 的 F4 覆盖、回读覆盖已由 T-16 腿 i 覆盖，均 2026-12-05）；**其余读取点（`query_dlss_optimal_range` 的 2 处表内名已迁，剩 6 处非表名）仍未迁移**，故「4 处同步」这件事本身没有消除。
- **（历史记录，2026-11-24 那批的状态；后续批次已改动 `dispatch` / `create_feature` 的调用点，见上）** 这次改动没有动 `dispatch` / `create_feature` 的任何调用点，也没有做任何帧时间测量；「多一层常量函数指针转发（`Setter<K>::fn`）在每帧路径上是否有可测开销」**未测** —— 已迁移的 6 处只在 `create_feature` 的单次创建路径内（`apply_render_preset` 由它调用），而 `dispatch` 才是每帧唯一入口。

**推进需要**

- ~~把 `dispatch` 的 17 处与 `create_feature` 的 12 处 Set 迁到 `set_typed`~~ **已完成（非 tex 的 20 处；tex 9 处当时有意保留，后于 2026-12-05 迁走，见下方说明）**。

> **2026-12-03 §29 第 1 件结果（E2 实机已过）**：**非 tex 的 20 处已按下面第 1 条迁完**（`dispatch` 12 + `create_feature` 8），**tex 的 9 处有意保留**本地外壳 `set_tex`。理由：本地外壳收 `ID3D11Texture2D *`，而 `set_typed<tex>` 的形参是 `ID3D11Resource *` —— 迁过去会把「必须是 2D 纹理」**放宽**成「任何资源」，是类型安全性下降，属负收益（tex 只有一个 setter，本就不存在「选错 kind」的风险）。
> **E2 实测**（一次单局会话，22:03:17–22:07:56 / 4 分 39 秒 / 帧号到 36130）：`ngx_core init ok=1` **1** 条、`create_feature ok=1` **1** 条、`ngx_core eval ok=` **37** 条、**`set_mismatch` 0 条**（这是 20 处 kind 正确性的实机判据）、`ngx_vt_guard trip` **0** 条、`ngx_vt_guard armed wrappers=9` 正常、画面正常（153 FPS）。该次会话的日志未随仓库提供。
> **诚实边界**：本批**未能**取得「机器码逐字节相同」这条原始判据（`.text` 与两个函数区间均变，`dispatch` −224 B / `create_feature` −16 B）；结构比对支持「无行为差异」但那是形态证据。放行依据改为 **实机日志 + 编译期 `static_assert` 链 + 单元测试套件**，不是机器码相同。

> **2026-12-05 §29 第 4 件结果（E1 + E2 均已完成）**：`query_dlss_optimal_range` 的 4 处 Set（`Width` / `Height` / `PerfQualityValue` / `RTXValue`）已从裸 `set_u32` / `set_i32` 迁到 `set_typed<表项>`；非 tex 的 `set_typed` 写入点由 20 处增至 **24 处**（不含 `apply_render_preset` 的 6 处 preset；含 preset 合计 30 处），全部由表项取名。`NGX_VT_GUARD_LOG` 四行未动，T-15 的语义通道（f 腿）因此新增 4 个对照点。
> **E1 实测**（基线 `e8ffa8e` + 本批 3 个文件）：构建输出含 `NgxBackend.cpp.obj` 与 `NgxShapeGuardTest.cpp.obj`；`NgxBackend.cpp` 仍 **6871** 行；形状守卫 **19 checks, 0 failures**；`--selfcheck` **0 failures**（N1 的锚点改为 `set_typed<kParamWidth>(p, display_w`、N23 改挂 `Color` 之后仍只红 T-15）；`--ledger` **44 条**全部恰好命中 + `cases=203, failures=0`；六道门 6/6 `EXIT=0` 且 `CONTENT=OK`（含 ctest 8/8）。四个变异（每次跑完逐字节恢复、`git hash-object` 与备份一致）：M-A 临时小 TU 用裸 `set_u32` 收 `int` ⇒ 编译通过、0 错误 0 告警（迁前的洞真实存在）；M-B 把 `display_w` 换成 `perf_quality` ⇒ 编译失败 `set_typed: 值类型与表项的 ParamKind 不匹配`；M-C 把表里 `kParamWidth` 的 kind 从 `u32` 改成 `i32` ⇒ 编译失败（同一条 `static_assert`）；M-D 把模板实参换成 `kParamHeight`、日志行不动 ⇒ 形状守卫红并报「语义通道不符」。
> **判据面变化（如实登记）**：这 4 个名字的**表侧 kind 写错**不再由 T-15 的文本集合判据抓，改由 `set_typed` 的编译期 `static_assert` 抓（更强）；`--selfcheck` 是文本级自证、表达不了编译期断言，故 N23 从 `Width` 改挂到仍有裸写点的 `Color`（表里 `tex` 改成 `i32`）。前提边界：该名字必须仍有 typed 写点、且实参类型恰为 `kind_value_t<原 kind>`。若日后只是**新增**一处裸 `set_u32(...)`，失效的仅是那处新增写点本身（既有 typed 写点仍守着表侧 kind），且 T-15 会同时重新对该名字的 kind 写错变红（N23 也会重新对它敏感）；只有把该名字的 typed 写点**换成**裸 setter，编译期保护才真的消失。
> **E2 实测（2026-12-05 10:48:30–10:54:40 / 6 分 10 秒 / 单局会话 / 153 FPS）**：`ngx_core backend=ngx`；`ngx_core init ok=1` **1** 条；`ngx_core create_feature ok=1` **1** 条；**`ngx_core eval ok=1` 53 条**（`eval ok=0` **0** 条）；**`set_mismatch` 0 条**；`ngx_vt_guard trip` 0 条（`ngx_vt_guard armed wrappers=9` 正常）；`ngx_zero_copy used_in=1 used_out=1`；render 1920x1080 → output 3840x2160（fmt 23）；画面与 2026-12-03 那次已通过的 E2 基线同型（高光区域过曝、几何与云层正常），帧数稳定 153。
> **迁移路径的直接证据**：`query_dlss_optimal_range` 在本次会话里对 **5 个档位各查一次，全部成功且比例正确** —— `pq=0 MaxPerf opt=1920x1080`（50%）、`pq=1 Balanced opt=2227x1253`（58%）、`pq=2 MaxQuality opt=2560x1440`（66.7%）、`pq=3 UltraPerformance opt=1280x720`（33.3%）、`pq=5 DLAA opt=3840x2160`（100%）。这 5 次查询共用同一对 `Width`/`Height`（u32）而 `PerfQualityValue`（i32）逐档不同：四处迁移里只要有一处写错槽位，厂商回调就会读到错误尺寸或读不到档位，区间不可能恰好是这组教科书比例。
> **残余**：tex 9 处仍走本地 `set_tex`（有意保留，见上）；读取侧（`query_dlss_optimal_range` 等 2 处表内名 + 7 处非表名）未迁；生成侧 `CreateFeatureInputKey` 清单与表项仍无联系。
> **同类注释遗留（下一批纯注释清理，未在本批做）**：`Dx11FsrBridge/NgxBackend.cpp` 的 `3715` / `4254` / `4281` / `4289` / `5430` / `6498` / `6499` / `6500` / `6511` 仍写着「⇒ set_u32 / ⇒ set_i32」，而它们下方已经是 `set_typed`（2026-12-03 那批遗留）；`Dx11FsrBridge/NgxParamGuard.h:476` 的「39 处 set_* 调用各自手写」与 `Dx11FsrBridge/NgxShapeGuardTest.cpp:2618` 的「39 处 set_* 调用（33 处未迁移 + 6 处 set_typed）」也已过期（现状 9 处未迁移 + 30 处 `set_typed`）。本批按「一次只做一件事」不动它们。

> **2026-12-05 §29 第 5 件结果（E1 + E2 均已完成）**：tex 9 处已从同文件的内联包装 `set_tex(p, name, tex, &gr)` 迁到模板外壳 `set_tex<表项>`；读取侧 `query_dlss_optimal_range` 的 `OutWidth` / `OutHeight` 2 处已从手写 `get_u32` 迁到 `get_typed<表项>`。外壳保留 `ID3D11Texture2D *` 形参，并以 `static_assert(Spec.kind == ngxguard::ParamKind::tex, ...)` 钉住 tex 侧 kind。
> **E1 实测**（C2 提交前）：`NgxBackend.cpp` **6873** 行；形状守卫 **19 checks, 0 failures**；`--selfcheck` **0 failures**；决策账本 **cases=203, failures=0**；`--selfcheck: 92 checks, 0 failures`；六道门 6/6 `EXIT=0` 且 `CONTENT=OK`（含 ctest 8/8）。负例三条：dispatch 侧一处 `set_tex<kParamColor>` 的模板实参换成 `kParamDepth`（日志行不动）⇒ 只红 T-15；表里 `kParamColor` 的 kind 由 `tex` 改成 `i32` ⇒ 编译失败 `C2338 static assertion failed: 'set_tex: 表项 kind 不是 tex'`；读取侧一处 `get_typed<kParamOutWidth>` 改回 `get_u32` ⇒ 只红 T-15（`Get 侧 typed 6 处，期望 7`）。
> **判据面净变化（计划 §四原样，如实登记）**：
>
> | 能力 | 迁前 | 迁后 |
> |---|---|---|
> | 「调用点写错宏名（Color 写成 Depth）」 | **文本抓不到**（集合相等，互换仍绿） | **不可能发生**（名字只来自表项） |
> | 「表里 kind 写错」 | 文本抓得到 | **文本抓不到**（旧 N23 迁后 `got [<全绿>]`），改由编译期 `static_assert` 承担 |
> | 「漏掉/多出一处调用」 | 没有闸门 | T-15 两条计数闸门（30 / 9）+ T-2 的 C 腿（9）+ T-19 g 腿（组内 5） |
> | 「模板实参换成同 kind 的另一表项而日志不动」 | 语义通道抓得到 | 语义通道抓得到（tex 也纳入，并有 `tex_logs==9` 覆盖闸门） |
> | `ID3D11Texture2D *` 严格性 | 保留 | **保留**（本方案不动形参类型） |
>
> **编译期保护的前提**：这条保护要求「每个 tex 表项至少有一个 `set_tex<表项>` 调用点」（当前 5 个 tex 表项 / 9 个调用点，全覆盖）。新增第 6 个 tex 表项而没有调用点时，这条保护不成立。
> **E2 实测（2026-12-05 13:02:09–13:06:08 / 约 4 分钟 / 单局会话 / 153 FPS）**：`ngx_core backend=ngx`；`ngx_core init ok=1` **1** 条；`ngx_core create_feature ok=1` **1** 条；**`ngx_core eval ok=1` 25 条**（`eval ok=0` **0** 条）；**`set_mismatch` 0 条**；`ngx_vt_guard trip` 0 条（`ngx_vt_guard armed wrappers=9` 正常）；`ngx_zero_copy used_in=1 used_out=1`；render 1920x1080 → output 3840x2160（fmt 23）；画面正常（角色、地形、植被、光照与远景都正确，无黑屏、无块状、无颜色错位），帧数稳定 153。
> **迁移路径的直接证据（`get_typed` 侧）**：`query_dlss_optimal_range` 本次对**全部 6 个档位各查一次**、全部成功，且比例正确 —— `pq=0 MaxPerf opt=1920x1080`（50.0%）、`pq=1 Balanced opt=2258x1270`（58.8%）、`pq=2 MaxQuality opt=2560x1440`（66.7%）、`pq=3 UltraPerformance opt=1280x720`（33.3%）、`pq=4 UltraQuality opt=2953x1661`（76.9%）、`pq=5 DLAA opt=3840x2160`（100.0%）。6 次查询共用同一对 `Width`/`Height`（u32）而 `PerfQualityValue`（i32）逐档不同：两处 `get_typed` 或四处 `set_typed` 里只要有一处写错槽位，厂商回调就会读到错误尺寸或读不到档位，区间不可能恰好是这组比例。
> **迁移路径的直接证据（`set_tex<表项>` 侧）**：`create_feature ok=1` 说明 `create_feature` 侧 4 处 `set_tex<表项>` + 8 处 `set_typed` 全部被 NGX 接受；`ngx_zero_copy used_in=1 used_out=1` 说明送进 Color / Output 两个键的确实是游戏纹理本体（NGX 未以「资源不可用」拒绝）。若把某个 tex 表项写错成另一个纹理（例如 Color 写成 Depth），最轻的表现是 `ngx_zero_copy fail` 后粘滞关零拷贝，最重的表现是画面错 —— 本次两者都没有。
> **连带改动**：形状守卫 **T-16** 的 token 文法从三种扩到四种（新增 `tex:kParamXxx`，对应 `set_tex<表项>`），`kCreateSetExempt` 里 4 条 `macro:Color/Depth/MotionVectors/Output` 随之改成 `tex:kParamColor/kParamDepth/kParamMotionVectors/kParamOutput`；写入点总数仍是映射 7 + 豁免 6 = **13**。
> **阅读提示**：本节上方 `:479`「残余」与 `:480`「同类注释遗留」是**第 4 件当时**的状态（那次之后注释清理与 tex 迁移都已做掉），`:502` 关于 T-16「只识别三种写法」也是**第 3 件当时**的口径 —— 三处均按「历史记录不改写」保留，现状以本条为准。

- ~~给 `diag_check_create_params` 的 Get 侧补对称的 typed 读取（`get_typed<Spec>`）与 kind 断言~~ **已完成（2026-12-03）**：`Getter<K>`（u32/i32/f32 三个特化；`tex` 不提供 —— Get 侧指针包装出参是 `void **`，与表项类型不匹配，误用即编译失败）+ `get_typed<Spec>`，5 处回读改为 `get_typed`；T-15 增 Get 侧三条腿（表项必须存在 / 调用点数 == `kExpectedGetTypedCalls` / 语义通道）。残余：调用行与日志行**整体互换**仍绿（与 Set 侧的同类残余同型，未覆盖）。
- ~~把生成侧 `CreateFeatureInputKey` 的字段清单收敛到同一张表~~ **已改判：不做单一来源，改为「多份手抄 + 判据互校」，并已于 2026-12-05 关闭（见「已解决」两节）**。理由有两条：① key 的唯一使用点是 `dispatch` 的重试判据，而该处（含 key 比对）本来就要在主链重排里重写，现在改会被推翻；② 「收敛到同一张表」这个前提只对一半字段成立 —— 10 个 key 字段里 6 个与 NGX 参数 1:1（`render_w` / `render_h` → Width / Height，`display_w` / `display_h` → OutWidth / OutHeight，`perf_quality` → PerfQualityValue，`create_flags` → DLSS_Feature_Create_Flags），`render_preset` 是 1:6（`apply_render_preset` 写 6 个 preset 键），而 `color_fmt` / `output_fmt` / `is_hdr` **根本不是 NGX 参数**（前者是 DXGI 格式，后者是 `resolve_is_hdr` 的决策结果）⇒ 硬并成一张表只会造出四不像。

> **2026-12-03 §29 第 3 件的替代手段：T-16（`Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `check_t16`）**
> T-6 只钉「结构体声明 / 比较链 / 单测扰动三处字段集相等」；若有人给 `create_feature` 新加一个 Set 而三处**一致地**都不加 key 字段，T-6 全绿，而后果是 key 判「相同」⇒ 该重试的自愈被静默跳过。T-16 补的正是这一形态：把 `create_feature` 函数体内的写入点集合与 `CreateFeatureInputKey` 的字段集合做**双向**核对 —— 每个写入点必须映射到一个 key 字段，或进豁免表并写明理由；每个 key 字段必须有来源。写入点总数由登记表条数派生（当前映射 7 + 豁免 6 = 13），另有 N25 / N26 / N27 三个内存变异与两条 fail-closed 子用例自证能变红。
> ⚠️ **T-16 不覆盖**（不得据此认为问题已消除）：`make_feature_input_key_from` 是否真的把 `inst.*` 填进对应 key 字段（填值链路）；`diag_check_create_params` 的 `get_typed` 回读与 Set 是否同源；豁免理由的语义正确性（只能人复核）；token 文法之外的写入形态（裸 `g_params->Set(...)`、不在行首的 `apply_*`、将来新加的写入包装）—— 判据只识别 `set_typed<...>` / `set_tex|set_u32|set_i32|set_f32(…NVSDK_NGX_Parameter_…)` / 行首 `apply_*()` 三种写法，改 `create_feature` 的写法时必须同步扩文法，否则腿 b 的计数闸门发现不了这种漏抓。
> 其余边界（与代码注释同口径）：① T-16 是**文本判据**，只证明源码文本对得上，不证明运行时行为；② 只看到 `call:apply_render_preset` 一处，**不覆盖 `apply_render_preset` 内部**的 6 个 preset 键（那层由 T-15 兜住）；③ 「表里多一条」**没有专属负例** —— 单边改动被腿 b（14≠13）与 d′ 挡住，只有「表 +1 且源码同时多一个重复站点」这种刻意双边改动才可能全绿；④ 第三张表 `kKeyFieldExempt[]` 是**文档性豁免**（腿 f 只单向使用它），表里多写一行不会红。
> 现存兜底不变：T-6 守三处一致；T-15 守参数表 ↔ 调用点。`kKeyFieldCount`（= 10）与 `kFiles[]` 的行数基线同样是**有意硬编码**的基线：结构体加减字段时必须同时改它。
- 每搬一块，对应单测从 0 条变成 ≥1 条；每块独立提交，按 `AGENTS.md` §一.3 一次只做一件事。

**相关代码位置**

- `Dx11FsrBridge/NgxParamSpec.h` 的 `enum class ParamKind`、`struct ParamSpec`、28 条 `kParamXxx` 表项、`kind_value_t`；`Dx11FsrBridge/NgxParamGuard.h` 的 `set_typed`、`get_typed`、`Setter<K>::fn`、`Getter<K>::fn`。
- `Dx11FsrBridge/NgxBackend.cpp` 的 `apply_render_preset`（6 处已迁移）、`dispatch`（5 处 `set_tex<表项>`）、`create_feature`（4 处 `set_tex<表项>`）、`diag_check_create_params`（5 个 `get_typed` 回读）、`query_dlss_optimal_range`（4 处 `set_typed` + 2 处 `get_typed`）、`make_feature_input_key_from`。
- `Dx11FsrBridge/NgxShapeGuardTest.cpp` 的 `check_t15`（表与调用点同集判据，靠 `table_pairs` / `code_pairs` 双向相等与 `code_matches` 的 fail-closed，另有 `NGX_VT_GUARD_LOG` 语义通道）；`check_t16`（`create_feature` 写入点 ↔ `CreateFeatureInputKey` 字段的双向交叉判据，含三张登记表）；`Dx11FsrBridge/NgxParamMap.h` 的 `CreateFeatureInputKey` 与 `same_feature_input_key`。

---

## 38. 收尾清理时判定「不划算」而留下的清理项（2026-12-04）

**现状**：本轮重构的收尾清理已删掉 460 行死代码与重复代码（`NgxBackend.cpp` 7276 → 6816；此后「四条静默失败路径补限频日志」再 +55 行；2026-12-06 再把十入口绑定与校验两份清单合并为一份、随后按需选用无 reactive 写回的 CS 变体并缓存深度视图 desc，至 7012 行；2026-12-07 提交 `0f877e0` 拆出 ComputeShader 编译与派发至 `Dx11FsrBridge/NgxShaders.h/.cpp`、提交 `a8508ed` 拆出 Provider 探测与十入口绑定至 `Dx11FsrBridge/NgxProviderProbe.h/.cpp`，当前 `NgxBackend.cpp` 为 **6385** 行），下面三组（原第一组已于 2026-12-05 完成，见文末「已解决」）经实测判定「收益与风险不匹配」而**主动留下**，不是遗漏。

**二、`feature_fail_key_valid` 的三次读取（约 −2 行）**
- 现状：同一条件在 3 行里各读一次；可压成一个局部量。
- 影响：无；只是重复读取。
- 推进需要：改 4 条账本字面（它们把这三行当副作用序列钉住）。2 行收益换 4 条账本改动，不划算。

**三、诊断段剩余 295 行（原计划整体外移 667 行，已完成 372 行）**
- 剩余：`sample_1x1_zero` + `diag_check_create_params`（151 行，含 5 处 `get_typed` ⇒ 会动 T-15 的扫描口径）、`dispatch_step_eval` 内的四段（88 行，在 dispatch 区内 ⇒ 会动 T-19 的 `#if` 对数）、六个 `ensure_init_*` 的 `qpc_us` 计时对（42 行，外移需要一个 `qpc_us` sink，实测只能省约 24 行）、`shutdown_all`/`dispatch_step_feature` 的 2 个小块（约 7 行）。
- 另一个小块（`dispatch_step_zerocopy` 里的探针调用）**不能**去掉 `#if`：它外层是 `zero_copy_requested()` + 原子读，release 下若保留调用会变成每帧两次原子读 —— 违反热路径红线。
- 推进需要：按段独立评估；`sample_1x1_zero` + `diag_check_create_params` 那一段与 `dispatch_step_eval` 内的四段这两块必须先改判据（T-15 的文件范围、T-19 的腿 h 期望值），属于「改判据比改代码多」的典型。

**四、剩余去重项（SEH 样板 7 处 / 深度格式映射 / `shutdown_all` 与 `destroy_instance` / 两个 provider 枚举 / 两处小重复；原 `D3DCompile` 3 段已并入 `NgxShaders.cpp` 共用编译辅助函数，三条 CS 派发已独立至 `NgxShaders.cpp`，十入口绑定与 Provider 探测已独立至 `NgxProviderProbe.h/.cpp`）**
- 现状：留在 `NgxBackend.cpp` 的条目逐行比对到「只差一个标识符」的粒度，但每条都要改**release 热路径**代码（SEH 包装、设备关停等），且每条都会动到 1–3 条账本或形状判据。
- **实测教训**：唯一做掉的一条（两张位名表合并）估算 −25 行，实际 **−8 行** —— 因为公共实现自身 37 行。其余条目的「可减行数」同样是上限而非净收益，按同比例折算，剩余去重项的可省行数远低于最初估算。
- 推进需要：逐条单独走 L1（计划 + 审核 + 实测），不建议打包做。

**影响（三组合计）**：不改不影响正确性；它们只是「还能再瘦一点」的空间。

**相关代码**：`Dx11FsrBridge/NgxBackend.cpp`、`Dx11FsrBridge/NgxShaders.h`、`Dx11FsrBridge/NgxShaders.cpp`、`Dx11FsrBridge/NgxProviderProbe.h`、`Dx11FsrBridge/NgxProviderProbe.cpp`、`Dx11FsrBridge/NgxParamGuard.h`、`Dx11FsrBridge/NgxParamSpec.h`、`Dx11FsrBridge/NgxDecisionsTest.cpp`、`Dx11FsrBridge/NgxShapeGuardTest.cpp`。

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
- **验证**：三套构型零错误重编并通过全量单测（`ctest` 3/3 + 8/8 + `TransparentJitterHookTest` 71/71 + `Fsr2FamilyTakeoverTest`）。

### 长期未定案路线问题归档关闭（原 §1，2026-12-04）

**关闭提交**：《docs(open-issues): 归档关闭原 §1 长期未定案路线问题》（`git log --oneline --grep=归档关闭原` 可定位）

**结论**：用户裁决直接关闭，不再投入：
- **DX11 FSR2 导出层路线**：现行 `Ffx12Backend`（native/ngx）主路线已稳定，不再推进 DX11 FSR2 导出层。
- **OptiScaler `Dx11wDx12` 帧生成闪退**：已知现象对应 `Ffx12Backend=native` + FFX FG 输入路径；`Ffx12Backend=ngx` + `FGInput=Upscaler` + `FGOutput=DLSSG` + HDR10 已于 2026-11-12 实测数万帧无崩溃，原 FFX 路径闪退不再跟进。

### Fufu Lua 安装脚本移除 `install.write_config`，直接沿用包内 `config.ini`（原 §12，2026-12-04）

**解决提交**：《fix(fufu): 移除 Lua 安装脚本中的 install.write_config，直接沿用包内 config.ini》（`git log --oneline --grep=install.write_config` 可定位）

**结论**：真实 FufuLauncher 实测证实 `install.write_config` 会**整份重渲染覆盖** `config.ini`（表里写死 `Version` 会把新包版本盖回旧号，省略 `Version` 则会直接删除包内 `Version = x.y.z`）。改为：
- 两个 Lua 安装脚本（`Install-FufuPlugin.lua`、`Install-FufuPlugin-Marketplace.lua`）彻底移除 `install.write_config` 调用，仅校验解压出的 `plugin_dir\config.ini` 存在，不再触碰清单与版本号（保持无 BOM、纯 CRLF、零注释）；
- 包内 `FufuGraphicsPlugin/config.ini` 补齐 `[TextureLoaderModPath]` 段、`[EnableReShade]` 保持 `Value = 0`（全显卡默认关，用户按需开启）、`[ResetConfigurations]` 设为 `Value = 1`（安装/升级后首次启动自动重置一次下层组件 ini 并自动写回 `0`），`Version` 仍由 `Version.cmake` 单一事实源维护；
- `Build-OnlineInstaller.ps1` 的 `Assert-FufuInstallerVersionSynced` 升级为反向断言两个 Lua 不含 `install.write_config` 与 `Version = "..."`，并校验 `config.ini` 版本与必备配置节；`Version.cmake` 规则注释同步。
- **验证**：Lua 编码/CRLF/零注释与 PS 5.1 `[Parser]::ParseFile` + 断言正反隔离实跑全通过，并经真实 FufuLauncher 安装验证通过。

### 代码注释悬空编号清理与 `NgxBackend.cpp` 行号自引用锚点化（原 §2，2026-11-14 / 2026-12-04）

**解决提交**：《docs(ngx): 将 NgxBackend.cpp 内漂移的本文件行号自引用改为函数与常量名锚点》（`git log --oneline --grep=行号自引用` 可定位）；前半段悬空编号清理已于 2026-11-14/15 完成。

**结论**：
- **悬空编号清理（2026-11-14/15）**：清理 `NgxBackend.cpp` / `Dx11FsrBridge.cpp` / `NgxBackend.h` 共 27 处旧版 AGENTS 章节引用与未定义审查编号，并在 `NgxBackend.cpp` 文件头为 `SDS` / `T-n` / `E0`–`E3` / `D-n` 补全就地图例（`docs/SDS_NgxBackend.md` 留归档分支不入库，就地图例为永久解法）。
- **本文件行号自引用锚点化（2026-12-04）**：将 `Dx11FsrBridge/NgxBackend.cpp` 中全部指向本文件自身的 16 处行号自引用（13 处裸 `:NNNN` + 2 处 `NgxInstance:269*` + 1 处 `655-659 行`）统一改为「函数名 + 常量名 / 字段名」稳定锚点（保留上游头与跨文件引用如 `nvsdk_ngx_defs.h:169`、`d3d11.h:8523`、`Ffx12Backend.cpp:*`、`SDS :231`）。
- **验证**：纯注释零逻辑改动 —— 剥掉全部注释后逐行比对 `NgxBackend.cpp` 非注释代码行与改前 100% 一致（`3,482 / 3,482` 行、`NON_COMMENT_DIFFS=0`）；三套构型零错误重编并通过全部单测，三套产物 DLL 大小与改前逐字节一致（`748,032 B` / `920,576 B` / `670,720 B`）。

### Ffx12 后端独立 depth 提取与 motion 解码拆分常数缓冲（原 §16，2026-12-04）

**解决提交**：《fix(ffx12): 独立 depth 提取拆出专属 depth_cb，消除与 motion_cb 共用 b0 隐患》（`git log --oneline --grep=depth_cb` 可定位）

**结论**：在 `Dx11FsrBridge/Ffx12Backend.cpp` 的 `InstanceRes` 中新增独立 16 B 常数缓冲 `depth_cb`（由 `ensure_pool` 创建、`release_instance_res` 释放），退回两次派发的 depth 提取段（`!merged_done && depth_ready`）改写并绑定 `r.depth_cb`（缓存 `cb_uploaded_depth`），`r.motion_cb` 专供独立 motion 解码（缓存 `cb_uploaded_flip`），与 `r.merged_cb` 三者彻底隔离。

- **E1 离线实测**（真卡 AMD Radeon RX 9070 XT `0x1002`，D3D11 硬件设备，直接 `#include "Ffx12ShaderSource.h"`）：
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
  ① 焦点块加 `BACKEND :` 行（`native` / `ngx`；`Ffx12Backend=auto` 时带 `auto=… vendor=…` 落位摘要），排在 `GPU :` 之后；取 `ffx12::backend()` 的真值而非 ini 字面量 —— `auto` 时 ini 里写的是 `auto`，实际落位由型号决定。
  ② `SDK :` → `FFX SDK :`、`FSR :` → `FFX :`；ngx 模式下两行标注 `(unused, backend=ngx)`，不再把未使用的 AMD SDK 与 `FSR?` 当成「这局在用什么」。两处改名与 `BACKEND :` 行**无条件生效**，故 native 也从三行变四行。
  ③ `ngx_core init ok=1` 行追加 `dlss=` / `source=` / `provider=` / `entry=`：`source` 取 `loaded` / `file` / `none`，用来区分「本进程已装载的模块」与「特征目录里的候选文件」；`dlss=` 取**已加载模块**的 FileVersion，模块未加载才退回特征目录里的文件，取不到打 `dlss=?` 而不省略字段（行格式要稳定，便于脚本比对）；`entry=` 是真正被绑上十个 `NVSDK_NGX_D3D11_*` 导出的模块路径，与「从哪条路找来的」`provider=` 是两个不同事实 —— 装外部实现时 `provider=` 常指向它自己，而真正提供入口的是另一份模块。版本与 entry 只在首次初始化成功时读一次、写一次。
  ④ `Dx11FsrBridge/CMakeLists.txt` 链 `version` 库；用直接链接而非 `GetProcAddress`（少一条运行期失败路径，依赖在加载期暴露，与 `FufuGraphicsPlugin/CMakeLists.txt` 同写法）。
- **原条目「DLSS 版本没有任何一行」不完全成立**：`ngx_log_cb` 透传的 `[NGXSecureLoadFeature] … nvngx_dlss.dll version: 310.9.16` 就是版本行，但它受 `NgxLogLevel>0` 与回调内 200 条硬限流约束，`NgxLogLevel=0` 时整条消失 ⇒ 需要一个不依赖日志等级、行格式稳定的自有字段。
- **⚠️ 如实记录的风险面**：`version.dll` **不是** KnownDLL（本机实测 KnownDLLs 共 38 项、无 VERSION）⇒ 这条 import 走标准 DLL 搜索顺序，**游戏 exe 目录优先于 System32**。这与仓库既有的 `user32` / `d3d11` / `dxgi` 属同一类风险面，不是本改动新引入的类别。
- **锁存缺陷（`987e43d` 修）**：版本读取原先「先置标志再读」，首次读失败会把 `dlss=?` 永久锁存；现改为**取到非空才锁存**。另：该行的版本字段在**首次初始化成功的那一局**内不可观测（代码在 `g_inited = true` 之后，而 `ensure_init` 首行即 `if (g_inited) return`，退避窗口只用于失败的 init），只有 `shutdown_all()` 之后重建才重读。

**实机验证**

- **2026-11-14，两次真实 ngx 会话（注册表 NGX）**：焦点块四行一致 —— `GPU : …` / `BACKEND : ngx` / `FFX SDK : (unused, backend=ngx)` / `FFX : (unused, backend=ngx)`；`ngx_core init ok=1 available=1 rc=0x1 dlss=310.9.16 source=loaded provider=nvidia_registry`。零回归：`create_feature ok=1` 各一次、`DISPATCH_FAILED` 零次。`source=loaded` 有独立价值：它证明版本取自本进程**已装载**的模块，而不是特征目录里的候选文件 —— 两条路可能给出同一版本号，只看数值无法区分。
- **2026-11-29，native 模式（本条原先唯一未验证项）**：`Ffx12Backend=native` 一局，块输出四行、无 `(unused…)` 标注：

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

### `Ffx12SingleInstance` 缺省 0 + NGX 后端强制单实例（2026-11-13 复核）

**~~旧结论（已证伪）~~**：曾记为「`d76a437` 把缺省由 0 改为 1 是有意修正，保留缺省 1，多实例场景无回归」。

**证伪依据**：`379f343`（2026-09-28）引入时缺省 1，是为绕开当时**全局单份**的 FFX12 GPU 互操作共享层；同日 `f9e52b3` 起该层已改为按 `instance_key` 独占（纹理/UAV/SRV/尺寸池/context/挂起槽全部按实例隔离，只剩 fence 全局），`68ed170`（2026-10-02）因此把缺省改为 0 全量接管，并实测左右 1:1 分屏两路各自 100% 接管（0 拒绝 / 0 吞掉 / 无覆盖层 / 无冻结）。`d76a437` 在合并 NGX 后端时把代码与模板双双改回 1，提交说明写「缺省值与发布 ini 对齐」——改动前两处**本来都是 0**，所谓对齐不成立，属回归。

**现结论**：缺省恢复 0（全量接管），两处同步：`Dx11FsrBridge/Dx11FsrBridge.cpp` 的读取点与 `Dx11FsrBridge.package.ini`；`scripts/Deploy-Bridge.ps1` 不写该键（新增为第四个「故意不写」的例外），缺键时走代码内建缺省 0。FFX 后端多机位场景回到 `68ed170` 的已验证行为。

**NGX 后端不同**：NGX 的 feature 与资源池是**真全局单实例**（`NgxBackend.cpp` 的 `g_inst`，v8 起不再是 map + LRU），只支持一条流水线。全量接管下两路视图交替派发时：尺寸/格式不同 ⇒ 每次 `instance_key` 变化都 `destroy_instance()` + `create_instance()`；尺寸格式全等 ⇒ 走跨 key 复用但每帧复位时域（原注释：否则两个视图的时域累积互相污染）。两种都不可能两路同时正常出图 ⇒ NGX 后端**无视该键**、一律只接管一个实例（`single_instance_takeover_effective()`），日志行 `ngx_core backend=ngx … single_instance=forced` 记录该强制。

**未验证**：NGX 后端多机位场景未实机复测（结论来自代码审计：全局唯一实例 + 逐 key 重建/复位两条路径都不可并发）；FFX 全量接管沿用 `68ed170` 的分屏实测，本次只改缺省值，未重跑。

### `Ffx12Backend=auto` 与 DLSS 运行时（2026-11-13）

**解决提交**：`af3f9ad`《feat(ngx): Ffx12Backend 支持 auto，按显卡型号选择后端》、`42020f2`《feat(installer): 新增「超分输入类型」，只装桥时也补 DLSS 运行时》。

**结论**：安装路径上「auto 在 RTX 上选中 ngx 却没有运行时」已不存在，auto 正向路径实测通过，随 2.5.0 发版。

- 安装器与桥共用一条判据（`srinput::uses_ngx()`：`ngx`，或 `auto` 且判为 RTX），补文件与选后端不再两套口径；落点两处（桥的特征目录 `payload\Bridge\ngx\` 与 OptiScaler 的组件目录），只下一次网。
- 主页新增「超分输入类型」行（界面 Auto / FFX / NVNGX ↔ ini `auto` / `native` / `ngx`），选完立刻写回**已安装**的 `Dx11FsrBridge.ini`；`scripts/Deploy-Bridge.ps1` 仍故意不写该键，保留用户原值。
- 非 RTX 想借外部实现呈现 DLSS 接口时，仍须显式选 NVNGX（写 `Ffx12Backend=ngx`）。
- 仍然成立的一条（**刻意保留，不算缺陷**）：运行时被手工删掉时，ngx 会 `init ok=0` 并逐帧 fail-open 到游戏原生 FSR2，不会自动改走 native —— 避免出现第二套可用性判据（`AGENTS.md` §五.1）。
- 已核对 2.5.0 两个归档（`dist\原神解帧FSR插件包_v2.5.0.7z` 与 `dist\github-release\GenshinFSRBridge_v2.5.0.7z`）里的 `payload/Bridge/Dx11FsrBridge.ini`：`Ffx12Backend=auto`、`NgxHdr=0`、`Ffx12SingleInstance=1`。末项是 2.5.0 自带的缺省回归（见本文《`Ffx12SingleInstance` 缺省 0 + NGX 后端强制单实例》一节）：两处当时确实同为 1，但值本身是错的，本轮已恢复 0。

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
- `build-release.yml` 新增正向断言：打包后按 UTF-16 查 `payload\Bridge\Dx11FsrBridge.dll` 里的 `Ffx12Backend` / `NgxRenderPreset` / `NgxHdr` / `ngx_hdr_decision`，缺任一即让构建失败 —— 以后不可能再静默降级成 NGX OFF。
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

**解决提交**：无单独提交（决策条目；`NgxDepthSrvFmt.h` 的 9 行表与 `Ffx12Backend.cpp` 的 6 case 均保持原样）。

**结论：不扩表、不新开批次、不对齐两份表。** 三条依据：

1. 两份独立实机会话（1006 + 1080 行）里 `47` / `46` / `39` / `56` / `22` 命中**全为 0**；`19` 出现 105 次（全部在 `ngx_in` 的深度槽）、`41` 出现 104 次（全部在 `ffx12_dispatch` 的深度槽 —— 那是静态默认值镜像，不是真实游戏格式）。`47` 的「实测可达」来自 11×3 宿主探针矩阵，不是游戏样本 ⇒ 扩 `47 → 46` 仍缺「真实游戏出现过该格式」这一层证据。
2. 本条自定的规则是「每一扩一行都要独立取证（探针 + 实机），不许凭族表推测扩」⇒ 拿到游戏侧样本之前不扩。
3. 两份表**结构本就不同**（`Ffx12Backend.cpp` 的 `GetDesc` 在重建判据内、且该 TU 没有限频日志基建），不能共用一张表 ⇒「不一致」不是缺陷，不需要对齐。

**已写清的关键事实（避免后来人重新推导）**：`X24_TYPELESS_G8_UINT`(47) 是 `SRV`-only 可达资源（`DS` / `DS|SRV` 都 FAILED、纯 `SRV` OK），当前落 `default` 得到 `R32_FLOAT` 视图 ⇒ 实测 `E_INVALIDARG`（异族）⇒ 必失败；它的正确映射是 **`47 → R24_UNORM_X8_TYPELESS`(46)**。`R32_TYPELESS`(39) 落 `default` 得 `R32_FLOAT` 与 39 同族 ⇒ 碰巧正确，无需登记。`R32_FLOAT`(41) / `R16_UNORM`(56) / `X32_TYPELESS_G8X24_UINT`(22) 未取证（41 保底同族 = 正确；56 / 22 保底异族 = 必失败）。

**重新开启的条件**：实机日志里出现 `fmt=47`（或 `0x2F`）/ `0x038`(56) / `0x016`(22) 时，按「独立取证 + 单独一次改动」推进 —— 尤其 56 / 22 一旦真出现就必失败。

### `ffx12_dispatch` 的 `fmt=` 在 ngx 后端下改为显式「不适用」（原 §36，2026-12-04）

**解决提交**：《feat(diag): ngx 后端下 ffx12_dispatch 的 fmt= 不再镜像初值》。

**做法（§36 的选项 ②）**：保留该行、位置与条数不变，在 `backend=ngx` 时改打 `fmt=-/-/-/-` 并追加 `fmt_src=init_mirror`；`backend=ffx12` 分支的拼接与改动前**逐字节相同**（token 级 1950/1950 一致，12 组输入求值全等）。

**为什么不选选项 ①（把整条日志搬进 ffx12 路径）**：那会改变 ngx 会话的日志行序列，需要重采全部基线，收益（少一行日志）远小于风险；选项 ② 只改一行内容，行数与出现时机都不变。

**原文两处事实需更正**：
1. 原文写「`g_input_*_fmt` 的全部写点都在 `Ffx12Backend::ensure_pool()` 里」—— 实际是**两处**：`ensure_pool()` 内一处与 `dispatch_gpu_shared()` 内一处；两处都在 `ffx12::dispatch` 的 ngx 分流早退之后，故「ngx 下是初值镜像」的结论不变。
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

**结论**：`ensure_depth_src_srv` 原先每帧无条件 `GetDesc`（一次虚调用 + 一整份 `D3D11_TEXTURE2D_DESC` 拷贝），而 `ensure_motion_src_srv` 与 `Ffx12Backend` 的同类实现都只在纹理身份变化时取。本次对齐：`GetDesc`、尺寸缓存、格式映射与 unmapped 日志整体移入重建分支；重建分支入口先把 `depth_src_w/h` 置 0（照 `Ffx12Backend` 的既有写法）。缓存命中路径不再有任何 D3D 调用。

**判据前提**：同一 `ID3D11Texture2D` 对象 ⇒ 同一份 desc —— 依据 D3D11 API 契约（资源创建后 `Width/Height/Format` 不可变，无 resize 接口；`ResizeBuffers` 只作用于 swapchain 后备缓冲且会重建资源对象）。

**验证（E1）**：六道门全绿；diff 逐行核对缓存命中路径无 `GetDesc` / `CreateShaderResourceView`。

**验证（E2，实机）**：`Ffx12Backend=ngx`、发布构建、`NgxLogLevel=1` 单局。`ngx_core create_feature ok=1`；深度相关失败行为 0 条（`depth_srv_fail` / `depth_srv_fmt_unmapped` / `depth_srv_skip` 均未出现）；NGX 标记的种类与条数与改动前同一配置的对照运行**完全一致**（`ngx_core`×24、`ngx_hdr_decision`×1、`ngx_inst`×1、`ngx_vt_guard`×1、`ngx_zero_copy`×3）；无崩溃标记，画面正常渲染。

**已知未验证 / 遗留**：① 帧成本收益**无法测量**（本机 PresentMon 非管理员运行直接 exit=1、ETW 采集需管理员权限，且 §二.5 禁止在每帧路径加计时探针）——本改动只声称「每帧少一次虚调用与一次结构拷贝」这一代码层面可数的事实。② `depth_srv_fmt_unmapped` 日志节奏由「每帧（限流后）」变为「每次重建一次」；格式是纹理属性而非每帧事实，每次重建记一次足够定位。③ 地址复用（游戏释放纹理、新纹理落在同一地址、裸指针比对假命中）为**既有风险**，与 `ensure_motion_src_srv` / `Ffx12Backend` 暴露面一致，根治需引用计数或代次计数，另立项。
