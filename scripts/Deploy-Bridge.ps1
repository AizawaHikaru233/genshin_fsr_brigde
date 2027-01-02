# Deploy-Bridge.ps1 — 把构建好的 Bridge 铺到实机路线（含备份与配置校验）
#
# 为什么需要它：实测踩过"只铺了一条路线"的坑——桥实际从插件路线加载（ReShade.ini
# 指向它），而我只铺了 Starward 路线，导致整场采集零输出、白排查一轮。
# 本脚本把所有**已知加载路线**一次铺齐，并显式校验关键开关是否生效。
#
# 用法：
#   .\Deploy-Bridge.ps1                      # 铺 DLL + 应用采集配置到所有路线
#   .\Deploy-Bridge.ps1 -SkipConfig          # 只铺 DLL，不动 ini
#   .\Deploy-Bridge.ps1 -Rollback            # 回滚到最近一次备份
#
# 只依赖构建产物（默认 $BuildDll = <仓库>\build-package-bridge\Dx11FsrBridge.dll，可用 -BuildDll 覆盖）。

[CmdletBinding()]
param(
    [string]$BuildDll = 'D:\FSR\build-package-bridge\Dx11FsrBridge.dll',
    [switch]$SkipConfig,
    [switch]$Rollback
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# 已知的桥加载路线（新增路线时在此登记）
# Starward = 目前活跃的插件加载路线；Legacy=$true 仅影响「跳过」时的提示文案。
$routes = @()

    $routes += @(
        @{ Name = 'Starward';         Dir = 'D:\miHoYo Games\Starward\原神解帧FSR插件包\payload\Bridge'; Legacy = $false }
    )

# 必须显式写入的功能键 —— **与 `Dx11FsrBridge\Dx11FsrBridge.package.ini` 的
# [Dx11FsrBridge] 段逐键一致**（改模板时同步改这里）。
#
# 为什么"全量写"而不是只挑几个关键键：本项目踩过多次"键不存在 ⇒ 依赖代码内建
# 缺省 ⇒ 缺省值一变无人察觉"的坑（RenderScaleMenu 曾整段消失、FbTransparentJitter
# 的旧键曾让修复静默失效）。逐键显式写入后，部署结果与发布模板逐字对齐。
#
# ⚠️ 诊断键（性能探针 / FSR2 输入纹理转储 / 逐 draw 与纹理追踪 / 着色器 dump 等）
#    已从发布版整块剔除：本清单与发布模板都不再包含它们；需要诊断请用开发构建。
#    Diagnostic keys are excluded from the release build - do not add them back here.
#
# ⚠️ 以下**故意不写进 `$configValues`** 的例外：
#    · FfxAsyncUpscale / FfxComputeQueue —— 由安装器按显卡自动写入（RDNA2→0、其他→1），
#      本脚本写死 1 会与它的按显卡判定打架；缺键时代码缺省分别为 1 / 1，且同步模式下 FfxComputeQueue 自动走 DIRECT；
#    · FfxDllPath / FfxFgDllPath —— 路径键：留空即自动探测随包 payload\AMD 或 OptiScaler 目录，本脚本不覆盖
#      用户自定义路径；
#    · FbUpscaleBackend —— **部署脚本不得静默改写用户已选的超分后端**（auto / native / ngx 三种都算）。
#      本脚本每次部署都跑，若在这里写死任何一个值，都会把用户手改的选择清掉，
#      而后端写错是**静默**的（回落到 native 只是性能/画质变化，不会崩、不会报错）。
#      缺键时走代码内建缺省——与发布模板同为 auto（load_config 的 lpDefault=L"auto"），
#      所以不写这个键也天然安全，用户手改的值也就保得住。
#    · FbSingleInstance —— 发布模板缺省 0=全部接管（FFX 后端多机位/分屏场景的正确值），
#      NGX 后端在代码里无视该键、一律按 1 处理。本脚本每次部署都跑，写死任一个值都会盖掉
#      用户的手改；缺键时走代码内建缺省（同为 0，load_config 的 lpDefault=0），故不写也安全。
#    · NgxRefuseUnsupported —— 实验 opt-in 键：写死 0 会在每次部署时把用户手改的 1 重置，
#      掐断该功能的现场样本通道；键缺失时代码内建缺省 0，故不写也安全。
#    · RenderScaleScales —— 9 档自定义渲染精度（可经 ini 或安装器修改）；绝不能每次部署写死默认值盖子用户自定义，
#      仅当目标 ini 缺失该键时由 Set-IniValueIfMissing 补写默认 0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,2.0。
#    · FbFrameGen / FbFrameGenBackend / FbLowLatency / FbLowLatencyBackend / NgxDlssgMode / NgxDlssgRenderPreset / NgxDlssgDilateMv / NgxMvPrecisionUpgrade / NgxClothDepthRepair / NgxLiveDsvDepth / NgxTransOutlineMvRepair / NgxSrMvDequant / XeFg*
#      —— 合并后的帧生成/低延迟/模式开关键：同样不覆写用户手改的值，仅缺键时由 Set-IniValueIfMissing 补默认
#      （FbFrameGen=0，FbFrameGenBackend=auto，FbLowLatency=on，FbLowLatencyBackend=auto，NgxDlssgMode=2x，NgxDlssgRenderPreset=0，NgxDlssgDilateMv=auto，NgxMvPrecisionUpgrade=0，NgxClothDepthRepair=0，NgxLiveDsvDepth=1，NgxTransOutlineMvRepair=0，NgxSrMvDequant=0，XeFgDllDir=''，XeFgMode=2x，XeFgBackend=auto，XeFgWmmaLayout=''，XeFgModel=''，XeFgCleanUi=0，XeFgSharp=1，XeFgTweaks=''，XeFgAsyncCompute=1，XeFgDilateMv=0）。
#    · FbOsd / FbOsdShowFps / FbOsdFpsCorner / FbOsdFpsCompact / FbOsdFpsLocked / FbOsdFpsAlpha / FbOsdUpdateMs
#      —— 内置 OSD 叠加层 / FPS 浮窗键：仅缺键时由 Set-IniValueIfMissing 补默认，不覆写用户手改。
$configValues = [ordered]@{
    # ---- 1. 核心功能 / Core features ----
    'Enabled'                   = '1'
    'FbUpscale'                     = '1'   # 代码内建缺省是 0 ⇒ 必须显式写 1（删掉 = 静默关闭）
    'FfxVersion'              = 'ffx-fsr4.x'
    'RenderScaleMenu'           = '1'   # 渲染精度 hook 总开关；显式写入避免"键不存在→依赖缺省"
    'RenderScaleCapUnlock'      = '1'   # 解除 >2560x1440 显示器强制锁 1.0 渲染精度的上限（默认 1=开）
    # ---- 2. 透明队列抖动修复（正式功能，默认开）/ FbTransparentJitter ----
    # 旧键 JitterFlag* 系列（Probe / Force / ProbeFrames / Hotkey）**已从源码移除**：
    # 正式版 DLL 里连键名都不存在，写进 ini **没有任何效果**，也不会再打印迁移告警。
    # 移除原因：命名像"只读诊断探针"，实际承担修复（用户为了关诊断写 Probe=0 会让修复
    # **静默失效**），且其热键在游戏里被吃掉。迁移目标就是下面的 FbTransparentJitter。
    'FbTransparentJitter'         = '1'   # 1 = 修复生效（默认，实机已验证）；0 = 回退游戏原行为
    # ---- 3. 绘制入口过滤（正式功能，默认开）/ Draw-entry filter ----
    'FbDrawEntryFilter'           = '1'   # 1 = 用 element_count==3 在调用入口早退（默认）
    'FbDrawEntryFilterCanary'     = '64'  # 保险抽样：每 64 个非 3 绘制放行 1 个（默认）
    # ---- 4. 传输与性能 / Transport & performance ----
    'FfxGpuInterop'           = '1'
    'FbD3D12SwapChain'       = '0'   # 共享 BackBuffer D3D12 代理（默认 0）
    'FfxFrameGenHudless'      = '1'   # 2026-12-23：Phase 2B 后处理完成/UI 前真 4K HUD-less 抓帧（HDR10 srv1_yflip / SDR bb_copy，默认 1；仅 native 帧生成生效）
    'FfxFgVersion'            = ''    # 2026-12-27：FFX 帧生成目标版本（空=自动选最高，如 4.0.2 / 3.1.6）
    'FfxFgDirectDispatch'     = '0'   # 2026-12-25：方案 2 NO_SWAPCHAIN_CONTEXT_NOTIFY 直派发帧生成（0=官方 FFX 交换链，1=直派发+半帧节拍，关闭 FG 时零残留直通）
    'FfxAntiLag2MaxFps'       = '0'   # 2026-12-25（Feat #1）：Anti-Lag 2 内置帧率上限（0=不限帧，上限 1000）
    'FbFastStateTracking'     = '1'   # 学到目标 PS hash 后旁路状态镜像钩子（必须为 1）
    # ---- 5. 画面参数（已按本游戏调优，勿改）/ Frame parameters ----
    # 运动解码：**必须为 1**。2026-09-18 实测 FfxMotionDecode=0（raw 变体）会**大幅加剧闪烁**
    # （所有切线明显的线条都闪）——游戏 motion 确为 R10G10B10A2 平方编码，raw 变体量纲错误。
    'FfxMotionDecode'         = '1'
    # 抖动模式 3 = 零中心（-(norm*width)+0.5）。模式 4 的值域是 [-1,0]、恒定带 -0.5px
    # 偏置 → 时域历史朝错误方向累积（DLSS M/L 上表现为网格黑线，其他模型上表现为
    # 高对比边缘闪烁）。这是 v2.0.0 起的已知缺陷，勿改回 4。
    'FbJitterMode'           = '3'
    # 抖动延迟：**退回 0（当前帧 jitter）**。2026-09-18 改为 1 后用户实测"画面整体变糊"
    # 且闪烁仍在 ⇒ 变糊来源是这一项（"预录滞后一帧"的判断在本游戏不成立）。
    'FbJitterDelay'          = '0'
    'FfxNonLinear'            = '1'   # 色彩空间：1（非线性，匹配原神 SDR 后处理 sRGB 空间，与代码内建缺省一致）
    'FbPqChain'               = '1'   # HDR10 交换链自动启用 GPU PQ↔FP16 线性链（SDR 自动旁路）
    'FbHdr'                   = '0'   # 共用 HDR 标志（非 PQ 链路径生效）
    'FfxAutoExposure'         = '1'
    'FbMotionScale'          = '1.0'
    'FfxVelocityFactor'       = '50'
    'FbDepthInverted'        = '1'
    'FbFovScale'             = '1.0'
    'FbCameraNear'           = '0.5' # 代码内建缺省是 0.25 —— 两者不同，勿删行
    'FbCameraFar'            = '6000.0'
    # ---- 6. FSR2 输入 / 蒙版 / 合成族 / FSR2 input, masks, compositing ----
    'FbMotionVectorScaleMode' = '1'
    'FbMotionVectorsJittered' = '0'
    'FbUseReactiveMask'       = '0'   # 共用 reactive 蒙版（默认 0）
    'FbFamilySkip'            = '1'   # 代码内建缺省是 0 ⇒ 删行会失去该优化
    'FbIl2CppHook'            = '1'   # 代码内建缺省是 0 ⇒ 删行会让桥接失效
    'FbReuseSameGeneration'  = '0'   # 开启会产生残像
    'FbFeatureFallback'      = '1'
    # 2026-12-18（NPC 名牌拖影根治）：世界空间名牌超分前分流 + display 原生清晰渲染（均默认 1=开）
    'FbNameplateOverlaySplit'     = '1'
    'FbNameplateOverlayHiRes'     = '1'
    # 2026-12-18（实验性角色描边倍率调节）：1.0 = 原样透传（默认）；"auto" = 按显示高度/1080自适应；手动范围 0.25..4.0（启动时生效）
    'FbOutlineWidthScale'         = '1.0'
    # 2026-12-18（配套角色描边 Z 偏移倍率）："auto" = 跟随宽度倍率自动补偿（默认）；手动范围 0.25..8.0（启动时生效）
    'FbOutlineZOffsetScale'       = 'auto'
    # 2026-12-18（PS5 体积云解锁）：放行 PC 被 m_PS5Only 锁住的体积云海（默认 1=开）
    'VolumetricCloudUnlock'     = '1'
    # 2026-12-19（自适应负 MipLODBias 与强制各向异性过滤）：默认双关（off / 0）
    'FbMipLodBias'                = 'off'
    'FbForceAnisotropy'           = '0'
    # ---- 7. NGX(DLSS) 后端 / NGX backend（后端由 FbUpscaleBackend=auto 按显卡型号选）----
    # 默认值逐键与 Dx11FsrBridge.package.ini 的 [Dx11FsrBridge] 段、以及代码内建缺省一致
    # （load_config 的 NGX 键解析段）。改这里必须四处同步改（load_config + 本脚本 + package.ini + 提交信息）。
    # ⚠️ FbUpscaleBackend **故意不在本表里**：见文件顶部"故意不写"的例外清单（那里不再写数字，避免与条目数漂移）。
    'NgxApplicationId'          = '1337'
    'NgxFeatureDirs'            = ''    # 空 = 自动探测含 nvngx_dlss.dll 的目录
    'NgxRenderPreset'           = '0'   # 0 = 六个 preset 参数都不设（默认，跟随 NGX）；5..15 可指定，5/6 废弃(E/F)、7~9/14/15 回退默认；越界回退 0 并告警
    'NgxSetFrameTimeDelta'      = '1'
    'NgxDepthScale'             = '1.0' # 深度提取归一化倍数（b0.x）。1.0 = 不改行为（默认）；>0 且 <=64。是否要非 1.0 需实机 A/B
    'NgxLogLevel'               = '1'   # 0=全关 1=error（默认，取证行已可见）2=info 3=debug
    'NgxPassthrough'            = '0'   # 1 = 两个 NGX 后端均跳过初始化与建 feature（不做超分），并自动强制 FbFailClosed=0
    'NgxProvider'               = 'auto' # NGX 实现来源：auto（默认）/ nvidia / external（非 N 卡经 OptiScaler）
    'NgxCrossKeyReuse'          = '1'   # 1 = key 变化但尺寸/格式全等时复用实例（消除角色界面切换 ~500ms 卡顿）；0 = 每次切换都销毁重建
    # ---- 日志（[Log] 段）/ Logging ----
    # 必须在这里写：Add-LogSection 只在**没有** [Log] 段时才补整段，
    # 而已部署的 ini 都已有 [Log] 段 → 段内的新键永远不会被补上（实测 queue_capacity 缺失）。
    'queue_capacity'            = '8192'
    # 0 = 关闭定期 flush（回到旧行为）；非 0 钳制到 [200, 10000]。默认 500。
    'flush_interval_ms'         = '500'
}
$logSection = @(
    '[Log]',
    '; level: off / error / warn / info / debug / trace（或 0..5：0=off）；越靠后越详细，只写该级及更严重的行；可用下方 [Log.Categories] 按子系统单独覆盖',
    'level=debug',
    'to_file=1',
    'to_debugger=0',
    'truncate_on_start=1',
    'max_file_kb=16384',
    'rotate_keep=2',
    'queue_capacity=8192',
    '; flush_interval_ms: 定期 flush 间隔（毫秒）。0 = 关闭（只在退出时 flush）；非 0 钳制到 [200, 10000]；默认 500',
    ';   超过 9 位的数字回落 500 并告警 log_flush_interval_too_long（写太长不会静默生效）',
    'flush_interval_ms=500',
    'compat_prefix=0',
    '',
    '[Log.Categories]',
    '; 按子系统覆盖全局等级；off 可彻底静默',
    'probe=debug',
    'upscale=debug'
)

function Set-IniValue {
    param([string]$Path, [string]$Key, [string]$Value)
    $lines = [IO.File]::ReadAllLines($Path, [Text.Encoding]::UTF8)
    $found = $false
    $out = New-Object System.Collections.ArrayList
    foreach ($line in $lines) {
        if ($line -match "^\s*$([regex]::Escape($Key))\s*=") {
            [void]$out.Add("$Key=$Value")
            $found = $true
        } else {
            [void]$out.Add($line)
        }
    }
    if (-not $found) {
        # ⚠️ 新键必须写进它所属的段，不能无脑追加到文件末尾。
        # 旧实现直接 Add 到末尾：而 Add-LogSection 会把 [Log] / [Log.Categories] 追加到
        # 文件最后 → 之后所有新键都落进 [Log.Categories] 段，被当成"分类名=等级"。
        # 实测后果：queue_capacity / FbPresentProbe 落进 [Log.Categories]，
        # 日志里出现 `categories=...,FbPresentProbe=ERROR`，而桥**从未读到这两个键**。
        $logKeys = @('level','to_file','to_debugger','truncate_on_start','max_file_kb','rotate_keep',
                     'queue_capacity','flush_interval_ms','compat_prefix','debugger_max_per_sec')
        $section = if ($Key -in $logKeys) { '[Log]' } else { '[Dx11FsrBridge]' }
        $sectionStart = -1
        $sectionEnd = $out.Count
        for ($i = 0; $i -lt $out.Count; ++$i) {
            if ($out[$i] -match '^\s*\[') {
                if ($sectionStart -ge 0) { $sectionEnd = $i; break }
                if ($out[$i] -match ('^\s*' + [regex]::Escape($section) + '\s*$')) { $sectionStart = $i }
            }
        }
        if ($sectionStart -lt 0) {
            [void]$out.Add("$section")
            [void]$out.Add("$Key=$Value")
        } else {
            # 插到该段末尾（下一个段头之前），并跳过段尾空行
            $insertAt = $sectionEnd
            while ($insertAt -gt $sectionStart + 1 -and $out[$insertAt - 1].Trim() -eq '') { $insertAt-- }
            $out.Insert($insertAt, "$Key=$Value")
        }
    }
    [IO.File]::WriteAllLines($Path, $out.ToArray(), [Text.UTF8Encoding]::new($false))
}

function Set-IniValueIfMissing {
    param([string]$Path, [string]$Key, [string]$Value)
    $lines = [IO.File]::ReadAllLines($Path, [Text.Encoding]::UTF8)
    foreach ($line in $lines) {
        if ($line -match "^\s*$([regex]::Escape($Key))\s*=") { return }
    }
    Set-IniValue -Path $Path -Key $Key -Value $Value
}

function Add-LogSection {
    param([string]$Path)
    $lines = [IO.File]::ReadAllLines($Path, [Text.Encoding]::UTF8)
    $text = $lines -join "`n"
    if ($text -match '(?m)^\s*\[Log\]\s*$') { return $false }  # 已有，不重复加
    # ⚠️ 必须插到 [Log.*] 子段（如 [Log.Categories]）**之前**，不能追加到文件末尾：
    # 追加到末尾会让 [Log] 位于 [Log.Categories] 之后，语义颠倒；
    # 且后续 Set-IniValue 的新键会落进 [Log.Categories]（见 Set-IniValue 注释）。
    $block = @(
        '; ==================== 日志系统（取代按内容猜等级）===================='
    ) + $logSection
    $insertAt = -1
    for ($i = 0; $i -lt $lines.Count; ++$i) {
        if ($lines[$i] -match '^\s*\[Log\.') { $insertAt = $i; break }
    }
    $out = New-Object System.Collections.ArrayList
    if ($insertAt -lt 0) {
        foreach ($line in $lines) { [void]$out.Add($line) }
        [void]$out.Add('')
        foreach ($line in $block) { [void]$out.Add($line) }
    } else {
        for ($i = 0; $i -lt $lines.Count; ++$i) {
            if ($i -eq $insertAt) {
                foreach ($line in $block) { [void]$out.Add($line) }
                [void]$out.Add('')
            }
            [void]$out.Add($lines[$i])
        }
    }
    [IO.File]::WriteAllLines($Path, $out.ToArray(), [Text.UTF8Encoding]::new($false))
    return $true
}

# 2026-11-10（与仓库规范对齐）：备份名统一为 `Xxx.dll.bak-YYYYMMDD-HHMM`（时分
#   HHMM 两位、不带秒），原格式带秒。改前已 grep 全仓库确认**没有任何代码解析这个 stamp**：
#   它只用于拼备份文件名，而 -Rollback 与 Toggle-BridgeDll.ps1 都用 'Dx11FsrBridge.dll.bak-*'
#   通配枚举、不解析时间串 ⇒ 改短不影响任何调用方，历史带秒的备份仍能被通配匹配到。
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$summary = New-Object System.Collections.ArrayList
# 2026-11-10（核心改进）：统计**真正成功**的路线数。原脚本在一条都铺不到时只打印一串
#   「跳过」然后正常 exit 0 —— 使用者看到一堆「跳过」很容易误以为已部署。现在 0 条即
#   失败退出（见文件末尾），让「看起来跑完了其实什么都没做」不可能静默通过。
$modeLabel = if ($Rollback) { '回滚' } else { '部署' }
$appliedCount = 0

foreach ($route in $routes) {
    $dir = $route.Dir
    if (-not (Test-Path -LiteralPath $dir)) {
        # 2026-11-10：历史路线（Legacy）在本机已不存在属预期，文案要与「新路线也找不到」
        #   区分开，否则真实的登记错误会被淹没在一片正常的「跳过」里。
        $why = if ($route.Legacy) { '路线已不存在则跳过（历史路线，本机可能已迁移）' } else { '**跳过：登记路线不存在**' }
        [void]$summary.Add("[$($route.Name)] $($why)：$dir")
        continue
    }
    $dll = Join-Path $dir 'Dx11FsrBridge.dll'
    $ini = Join-Path $dir 'Dx11FsrBridge.ini'
    # default_config 与 Bridge 同级（都在 payload\ 下）：<dir>\..\default_config。
    # 旧写法 Split-Path(Split-Path $dir -Parent) -Parent 多推了一级——Starward 布局
    # 直接使用 (payload\Bridge) 的父级 (payload\default_config)，避免静默不同步
    # （实测模板曾长期停留在旧键值、无 [Log] 段）。
    $defIni = Join-Path (Split-Path $dir -Parent) 'default_config\Dx11FsrBridge.ini'

    if ($Rollback) {
        $bak = Get-ChildItem $dir -Filter 'Dx11FsrBridge.dll.bak-*' |
               Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($null -eq $bak) { [void]$summary.Add("[$($route.Name)] 无备份可回滚"); continue }
        Copy-Item -LiteralPath $bak.FullName -Destination $dll -Force
        $rbSize = (Get-Item $dll).Length
        $rbSha = (Get-FileHash $dll -Algorithm SHA256).Hash.Substring(0, 16)
        [void]$summary.Add(("[{0}] 已回滚到 {1}  ->  {2}  {3} B  sha256={4}" -f $route.Name, $bak.Name, $dll, $rbSize, $rbSha))
        $appliedCount++
        continue
    }

    # 冲突检查：DLL 被占用说明游戏在跑，替换会失败或产生半写文件
    try {
        $fs = [IO.File]::Open($dll, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
        $fs.Close()
    } catch {
        [void]$summary.Add("[$($route.Name)] **跳过：DLL 被占用（游戏在运行）**")
        continue
    }

    $before = if (Test-Path $dll) { (Get-Item $dll).Length } else { 0 }
    if (Test-Path -LiteralPath $dll) {
        # 备份失败必须中止：不能静默继续覆盖导致无回滚点。
        Copy-Item -LiteralPath $dll -Destination (Join-Path $dir "Dx11FsrBridge.dll.bak-$stamp") -Force
    }
    Copy-Item -LiteralPath $BuildDll -Destination $dll -Force
    $after = (Get-Item $dll).Length
    # 2026-11-10：摘要取 SHA256 前 16 位（原为 8 位）。8 位只有 32 bit，多份构建撞车概率不可忽略，
    #   16 位足以人工比对又不至于把 summary 撑爆。
    $sha = (Get-FileHash $dll -Algorithm SHA256).Hash.Substring(0, 16)

    $cfgNote = 'config 未改'
    if (-not $SkipConfig -and (Test-Path -LiteralPath $ini)) {
        Copy-Item -LiteralPath $ini -Destination (Join-Path $dir "Dx11FsrBridge.ini.bak-$stamp") -Force
        foreach ($k in $configValues.Keys) { Set-IniValue -Path $ini -Key $k -Value $configValues[$k] }
        Set-IniValueIfMissing -Path $ini -Key 'RenderScaleScales' -Value '0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,2.0'
        Set-IniValueIfMissing -Path $ini -Key 'FbFrameGen' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'FbFrameGenBackend' -Value 'auto'
        Set-IniValueIfMissing -Path $ini -Key 'FbLowLatency' -Value 'on'
        Set-IniValueIfMissing -Path $ini -Key 'FbLowLatencyBackend' -Value 'auto'
        Set-IniValueIfMissing -Path $ini -Key 'NgxDlssgMode' -Value '2x'
        Set-IniValueIfMissing -Path $ini -Key 'NgxDlssgRenderPreset' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'NgxDlssgDilateMv' -Value 'auto'
        Set-IniValueIfMissing -Path $ini -Key 'NgxMvPrecisionUpgrade' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'NgxClothDepthRepair' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'NgxLiveDsvDepth' -Value '1'
        Set-IniValueIfMissing -Path $ini -Key 'NgxTransOutlineMvRepair' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'NgxSrMvDequant' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgDllDir' -Value ''
        Set-IniValueIfMissing -Path $ini -Key 'XeFgMode' -Value '2x'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgBackend' -Value 'auto'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgWmmaLayout' -Value ''
        Set-IniValueIfMissing -Path $ini -Key 'XeFgModel' -Value ''
        Set-IniValueIfMissing -Path $ini -Key 'XeFgCleanUi' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgSharp' -Value '1'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgTweaks' -Value ''
        Set-IniValueIfMissing -Path $ini -Key 'XeFgAsyncCompute' -Value '1'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgDilateMv' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'XeFgSoftLowLatency' -Value '1'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsd' -Value '1'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdShowFps' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdFpsCorner' -Value 'auto'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdFpsCompact' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdFpsLocked' -Value '0'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdFpsAlpha' -Value '0.45'
        Set-IniValueIfMissing -Path $ini -Key 'FbOsdUpdateMs' -Value '500'
        $added = Add-LogSection -Path $ini
        # 重置模板同步（防止升级后模板不同步）
        if (Test-Path -LiteralPath $defIni) {
            Copy-Item -LiteralPath $defIni -Destination "$defIni.bak-$stamp" -Force
            foreach ($k in $configValues.Keys) { Set-IniValue -Path $defIni -Key $k -Value $configValues[$k] }
            Set-IniValueIfMissing -Path $defIni -Key 'RenderScaleScales' -Value '0.5,0.6,0.7,0.8,0.9,1.0,1.2,1.5,2.0'
            Set-IniValueIfMissing -Path $defIni -Key 'FbFrameGen' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'FbFrameGenBackend' -Value 'auto'
            Set-IniValueIfMissing -Path $defIni -Key 'FbLowLatency' -Value 'on'
            Set-IniValueIfMissing -Path $defIni -Key 'FbLowLatencyBackend' -Value 'auto'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxDlssgMode' -Value '2x'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxDlssgRenderPreset' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxDlssgDilateMv' -Value 'auto'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxMvPrecisionUpgrade' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxClothDepthRepair' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxLiveDsvDepth' -Value '1'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxTransOutlineMvRepair' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'NgxSrMvDequant' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgDllDir' -Value ''
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgMode' -Value '2x'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgBackend' -Value 'auto'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgWmmaLayout' -Value ''
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgModel' -Value ''
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgCleanUi' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgSharp' -Value '1'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgTweaks' -Value ''
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgAsyncCompute' -Value '1'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgDilateMv' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'XeFgSoftLowLatency' -Value '1'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsd' -Value '1'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdShowFps' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdFpsCorner' -Value 'auto'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdFpsCompact' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdFpsLocked' -Value '0'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdFpsAlpha' -Value '0.45'
            Set-IniValueIfMissing -Path $defIni -Key 'FbOsdUpdateMs' -Value '500'
            [void](Add-LogSection -Path $defIni)
            $cfgNote = if ($added) { 'config 已改（含新增 [Log] 段）+ default_config 同步' } else { 'config 已改 + default_config 同步' }
        } else {
            $cfgNote = if ($added) { 'config 已改（含新增 [Log] 段）' } else { 'config 已改' }
        }
    }

    # 2026-11-10：成功行必须能一眼核对"到底写了哪个文件"——打印完整 DLL 路径 + 大小 +
    #   SHA256 前 16 位（原先是 8 位，且不含路径，只能靠路线名反推）。多路线时同名 DLL
    #   分散在不同目录，路径是唯一能区分它们的字段。
    [void]$summary.Add(("[{0}] 已写入 {1}  {2} B  sha256={3}  (原 {4} B)  {5}" -f $route.Name, $dll, $after, $sha, $before, $cfgNote))
    $appliedCount++
}

Write-Host ""
Write-Host "$($modeLabel)结果 / Deploy summary:" -ForegroundColor Cyan
foreach ($line in $summary) { Write-Host "  $line" }
Write-Host "  合计：$appliedCount / $($routes.Count) 条路线已$($modeLabel)" -ForegroundColor Cyan

# 2026-11-10（本改动的核心目的）：0 条成功必须以非 0 退出码失败。
#   原来的行为是一条都没铺时也只打印一串「跳过」然后正常退出，使用者极易误判成
#   「跑完了、已部署」——实测本机两条旧路线都不存在时正是这种静默空转。
#   现在：0 条 → Write-Error（醒目）+ exit 1。注意这里**不能**用 throw：$ErrorActionPreference
#   已是 Stop，throw 会在打印前把控制权交给调用方，退出码不可控；显式 exit 1 才确定。
#   同时提示"至少有一条"是真实条件（不是永远成立），故只陈述当前判定，不承诺将来。
if ($appliedCount -eq 0) {
    Write-Host ""
    Write-Host "已登记路线（逐条 Test-Path 复核）:" -ForegroundColor Yellow
    foreach ($route in $routes) {
        $state = if (Test-Path -LiteralPath $route.Dir) { '存在' } else { '不存在' }
        Write-Host ("    [{0}] {1}  ({2})" -f $route.Name, $route.Dir, $state) -ForegroundColor Yellow
    }
    Write-Host "  这不是成功：一条都没写。请先确认实机加载路线，再把正确目录登记进路线表。" -ForegroundColor Red
    # -ErrorAction Continue 必须显式给出：$ErrorActionPreference 已是 Stop，否则 Write-Error
    #   会立刻抛终止错误、跳过下一行的 exit 1，退出码就落到调用方/宿主手里，不再是本脚本决定。
    Write-Error ("[$modeLabel] 没有任何路线成功：0 / {0} 条。所有登记路线的目录都不存在，或 DLL 全部被占用。" -f $routes.Count) -ErrorAction Continue
    exit 1
}

if (-not $Rollback) {
    Write-Host ""
    Write-Host "校验清单（下次采集时先看这几行）:" -ForegroundColor Cyan
    Write-Host "  1. logger effective level=... flush_interval_ms=... categories=..." -NoNewline
    Write-Host " file=... queue_capacity=...  ← 日志器生效确认"
    Write-Host "  2. swapchain_hook_decision install=1 present=.. controls=.. color=..      ← 交换链钩子决策（本轮修复）"
    Write-Host "  3. hooked D3D11CreateDevice / rtv_bind_target                            ← D3D11 钩子是否装上"
    Write-Host "  4. transparent_jitter_installed ... force=1                              ← 透明队列抖动修复是否生效（正式功能）"
}

