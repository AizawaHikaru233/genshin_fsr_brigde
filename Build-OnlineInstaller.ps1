# Build-OnlineInstaller.ps1 — 发布包构建入口（本地 7z 包 / GitHub 发布包 / 芙芙商城包）。
#
# ── 打包产物清理规则（每次运行都执行；实现见 Remove-DistArtifacts）────────────
# ① 打包产物**每次编译都先清理再重建**：本脚本在编译**之前**按**模式**删除 dist 下
#    所有由本流程产生的产物文件与中间 stage 目录（模式清单见 $script:distArtifactPatterns）。
#    清理必须按模式做、不能列死文件名 —— 历史缺陷正是清理 glob 漏了 GitHub 包的命名前缀
#    `GenshinFSRBridge_v*`（含被解压出来的同名目录），于是 2.2.0 的旧包与旧目录在出
#    2.3.0 时仍留在 dist 里（有误发风险）。
#    清理失败（产物被解压工具 / 启动器 / 资源管理器预览占用）会**直接报错中止**，
#    绝不静默跳过 —— 静默跳过会让人以为"清了"其实没清。
# ② 已解压、已部署的安装目录**不清理**：本脚本只动 dist 下的构建产物，不触碰任何已部署
#    目录（例如 Starward 启动器的插件包目录、芙芙启动器的插件目录）。
#    这些目录升级一律走**手动增量替换**（覆盖同名文件、保留用户配置与用户新增文件），
#    不做整目录清空 —— 清掉会毁掉一个正在用的安装。
#    安装器侧对应说明见 README.md「构建」与 Installer/README.md。
# ③ 只清 dist 下**本流程自有**的模式，**不删整个 dist**：dist 里可能还有人工放入的调试包、
#    发布笔记或验证目录，它们不属于本流程。整个删除会牵连这些无关内容。
#    唯一例外是 $script:distOwnedDirectories：完全由本脚本生成、每轮都会重建的目录。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File .\Build-OnlineInstaller.ps1 [-Configuration Release]
#   [-GithubOnly] [-FetchUpstream] [-SevenZipPath <7z.exe>] [-SignPfx <pfx> | -SignThumbprint <sha1>]
[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo', 'MinSizeRel')]
    [string]$Configuration = 'Release',
    [switch]$GithubOnly,
    [switch]$FetchUpstream,
    [string]$SevenZipPath,
    # 使用 Tauri GUI 安装器（Installer\app）：包根放 GenshinFSRBridgeInstaller.exe，
    # 解帧工具收进 payload\FpsUnlocker（安装器原地启动它），其余（payload 组件、license、
    # Package-Version.txt 等）由本脚本组装。旧 PS1 脚本安装器已移除。
    # 保留 -GuiInstaller 只为兼容旧命令行，可省略。
    [switch]$GuiInstaller,
    # GUI 安装器 exe 路径；留空则用 Installer\app\GenshinFSRBridgeInstaller.exe。
    [string]$GuiInstallerExe,
    # ---- 代码签名（可选）----
    # 只签本项目**自己编译**的 4 个自有 DLL 与 GUI 安装器；上游组件（OptiScaler/ReShade/DLSS/FFX/
    # FPS Unlocker）一律不签 —— 给别人的二进制签名等于冒充来源。
    # 证书优先用 $SignPfx（配合环境变量 FSR_SIGN_PFX_PASSWORD），其次 $SignThumbprint（证书+私钥
    # 已在证书存储里，例如硬件令牌）。都不给则不签名，但只要配了证书而签失败就**直接报错中止**。
    [string]$SignPfx = $env:FSR_SIGN_PFX,
    [string]$SignThumbprint = $env:FSR_SIGN_THUMBPRINT,
    [string]$SignTimestampUrl = 'http://timestamp.digicert.com',
    # 必须签名：没配证书也直接报错（默认关闭，避免 CI/临时构建被迫配证书）
    [switch]$RequireSigning
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.Encoding]::UTF8

$root = [IO.Path]::GetFullPath((Split-Path -Parent $PSCommandPath))

# ---- 签名配置解析（规则唯一实现见 scripts\SigningConfig.ps1，签名脚本共用同一份）----
# 未配置 = 不签名（但会打印一次醒目警告，避免"安静地发出未签名包"）。私钥路径**不写进仓库**：
# 本机用 `%LOCALAPPDATA%\FSR\signing\pfx-path.txt` 指到实际位置（换仓库/换盘符只改那一行）。
. (Join-Path $root 'scripts\SigningConfig.ps1')
$script:signCert = Resolve-SigningCertificate -Pfx $SignPfx -Thumbprint $SignThumbprint -AllowMissing
$script:signingEnabled = $script:signCert.Configured
if (-not $script:signingEnabled -and $RequireSigning) {
    throw ('-RequireSigning 要求签名，但没有可用证书：请用 -SignPfx / -SignThumbprint，或先跑 ' +
        'scripts\New-SigningCertificate.ps1 生成，或在 `%LOCALAPPDATA%\FSR\signing\pfx-path.txt` 写一行 PFX 路径。')
}
$script:signWarned = $false
$guiInstallerSource = Join-Path $root 'Installer\app'
$guiInstallerExe = if ([string]::IsNullOrWhiteSpace($GuiInstallerExe)) {
    Join-Path $guiInstallerSource 'GenshinFSRBridgeInstaller.exe'
}
else { [IO.Path]::GetFullPath($GuiInstallerExe) }
if (-not (Test-Path -LiteralPath $guiInstallerExe -PathType Leaf)) {
    throw "找不到 GUI 安装器 exe：$guiInstallerExe（先跑 Installer\app\build-app.ps1）"
}
$packageAssets = Join-Path $root 'assets\FpsUnlockPackage'
$fufuSource = Join-Path $root 'FufuGraphicsPlugin'
$fufuBuild = Join-Path $root 'build-package-fufu-graphics'
$fufuDll = Join-Path $fufuBuild 'FSR-Bridge-Plugin.dll'
$dist = Join-Path $root 'dist'
$optiRuntime = Join-Path $root 'SharedResources\OptiScaler\runtime'
# FFX 运行时优先用 AMD 官方 release 的 signedbin 版本（tools\Update-UpstreamComponents.ps1 -Component FfxSdk），
# 缺失时回退到 OptiScaler 自带的那份（兼容旧包）。
$ffxRuntime = Join-Path $root 'SharedResources\AMD'
$ffxDll = if (Test-Path -LiteralPath (Join-Path $ffxRuntime 'amd_fidelityfx_upscaler_dx12.dll') -PathType Leaf) {
    Join-Path $ffxRuntime 'amd_fidelityfx_upscaler_dx12.dll'
}
else {
    Join-Path $optiRuntime 'amd_fidelityfx_upscaler_dx12.dll'
}
$dlssRuntime = Join-Path $root 'SharedResources\NVIDIA\DLSS'
$dlssStreamlineRuntime = Join-Path $root 'SharedResources\NVIDIA\Streamline'
$unlockerRuntime = Join-Path $root 'SharedResources\FpsUnlocker\runtime'
$reshadeRuntime = Join-Path $root 'SharedResources\ReShade\runtime'
$bridgePackageConfig = Join-Path $root 'Dx11FsrBridge\Dx11FsrBridge.package.ini'
$bridgeBuild = Join-Path $root 'build-package-bridge'
$antiBuild = Join-Path $root 'build-package-antiplayermosaic'
$tloaderSource = Join-Path $root 'TextureLoader'
$tloaderBuild = Join-Path $root 'build-tloader-gdds'
# TextureLoader.ini 的**唯一权威源**在组件源码目录（`TextureLoader\TextureLoader.ini`），
# 与 Bridge 的做法一致（Bridge 的权威源是 `Dx11FsrBridge\Dx11FsrBridge.package.ini`，
# 打包脚本第 256/324/454/487 行从那里取用，`SharedResources` 下**不保留副本**）。
# 2026-09-19：原先 SharedResources 下另有一份同名副本，已删除并统一到源码目录。
$tloaderConfig = Join-Path $tloaderSource 'TextureLoader.ini'
$script:bridgeDll = $null
$script:antiDll = $null
$script:tloaderDll = $null

# ── 规则①：本流程在 dist 下产生的产物 / 中间目录的清理模式 ──────────────────────
# 全部按**模式**匹配（而非列死版本号文件名），新增版本号无需改这里。
# 已知产物清单（脚本内 Join-Path $dist 的全部落点）：
#   dist\原神解帧FSR插件包_v<ver>.7z                 本地发布包（7z；历史版本曾用 .zip）
#   dist\原神解帧FSR插件包Lite_* / Full_*.7z|.zip     历史命名（保留兼容）
#   dist\芙芙启动器插件包Lite_* / Full_*.zip          历史命名（保留兼容）
#   dist\FSR-Bridge-Plugin.v<ver>.zip                芙芙启动器商城包
#   dist\GenshinFSRBridge_v<ver>.7z                  GitHub 发布包在 dist 的中间产物
#                                                    （-GithubOnly 时会留在 dist）
#   dist\GenshinFSRBridge_v<ver>\                    同名目录：手工解压该包做验证时的遗留
#   dist\github-release\GenshinFSRBridge_v<ver>.7z   GitHub 发布目录（整目录由本脚本重建）
#   dist\.fps-full-stage\ .fps-github-stage\ .fufu-marketplace-stage\  中间 stage 目录
$script:distArtifactPatterns = @(
    '原神解帧FSR插件包_v*',
    '原神解帧FSR插件包Lite_*',
    '原神解帧FSR插件包Full_*',
    '芙芙启动器插件包Lite_*',
    '芙芙启动器插件包Full_*',
    # ⚠️ 这一条是历史缺陷的根因：旧清理 glob 只覆盖 `原神解帧FSR插件包_v*` 与
    # `FSR-Bridge-Plugin.v*`，漏了 GitHub 包的命名前缀，于是旧包/旧解压目录无限累积。
    # 该模式同时匹配文件（.zip）与目录（解压出来的同名目录）。
    'GenshinFSRBridge_v*',
    'FSR-Bridge-Plugin.v*',
    # 仅列出本脚本真实创建并重建的 stage 目录，避免通配模式误删用户手工放入 dist 的文件。
    '.fps-full-stage',
    '.fps-github-stage',
    '.fufu-marketplace-stage'
)
# 完全由本脚本生成、每轮都会重建的目录：连目录本身一起删（含 github-release\GenshinFSRBridge_v*）。
$script:distOwnedDirectories = @('github-release')
$script:cleanupFailureHint = '常见原因：该文件正被占用（资源管理器预览、解压工具 / 7-Zip 窗口、' +
    '启动器或游戏正在读取该包）。请关闭占用程序后重新运行本脚本。清理失败**不会**被静默跳过 —— ' +
    '否则 dist 会同时留有旧包与新包，存在误发风险。'

function Get-BridgeVersion {
    $version = [string](Get-Item -LiteralPath $bridgeDll).VersionInfo.FileVersion
    if ($version -notmatch '^(\d+\.\d+\.\d+)') {
        throw "编译产物 Dx11FsrBridge.dll 缺少有效文件版本：$version"
    }
    return $matches[1]
}

# ── 构建入口的控制台代码页闸与构建目录码页认证（2026-12-03，见 docs/OPEN-ISSUES.md 的 §20 条目与 AGENTS.md §三 #28）──────────
# CMake + Ninja + MSVC 下 configure 与 build 的控制台代码页必须逐字节一致：
# msvc_deps_prefix 在 CMakeFiles\rules.ninja 里按 configure 时码页写入，cl.exe /showIncludes
# 按 build 时码页输出前缀，Ninja 比较**字节**。两者不配套 ⇒ 所有 #include 依赖记录丢失 ⇒
# 改头文件不重编（AGENTS.md §三 #28）。
# 本判据与 TextureLoader/build.ps1 的对应函数是同一判据（含同一段修复文案与同一编码读法），
# 改动其一必须同步另一处。
# 范围：只约束**经本脚本**发起的 configure/build；手工 cmake -S/-B 不受约束。

function Set-ConsoleCodePage65001
{
    # 判据 A（硬失败闸）：把控制台活动代码页切到 65001，并**回读确认**。
    # 2026-12-03：configure 与 build 的控制台码页不一致时，CMakeFiles\rules.ninja 记录的依赖前缀
    # 与 cl.exe 实际输出对不上，改头文件后增量构建会静默复用旧 .obj（AGENTS.md §三 #28）。
    # 回读必须按「值 ≠ 65001 ⇒ 失败」判定：实测 chcp 失败后回读是原码页而不是空值，
    # 且 cmd /c chcp 自身 exit=0 —— 既不能靠空值，也不能靠 exit code。
    $null = & cmd.exe /c 'chcp 65001 >nul 2>&1'
    $readback = ((& cmd.exe /c 'chcp') -join ' ').Trim()
    $m = [regex]::Match($readback, '(\d+)\s*$')
    $active = -1
    if ($m.Success) { $active = [int]$m.Groups[1].Value }
    if ($active -ne 65001)
    {
        $shown = if ($m.Success) { [string]$active } else { '无法解析（原始输出：' + $readback + '）' }
        throw ('控制台活动代码页不是 65001（当前值：' + $shown + '；要求值：65001）。' +
            '本脚本的 configure 与 build 必须在同一个控制台代码页下执行：否则 CMakeFiles\rules.ninja 的' +
            '依赖前缀与 cl.exe 实际输出不一致，改头文件后增量构建会静默复用旧 .obj（AGENTS.md §三 #28）。' +
            '注意：不要用 [Console]::OutputEncoding 代替本检查 —— 实测设置它之后活动代码页仍然是 936，' +
            '它只影响 PowerShell 自身的输出编码，不改变控制台代码页。')
    }
    return $active
}

function Get-BuildDirCodePageFixText
{
    # 统一动作文案：A 类（第一步 REJECT）与 B 类（第二步 FAIL）共用这一份，逐字相同。
    # 2026-12-03：三步的顺序与「同一个 65001 环境」都是实测结论 —— 只删 CMakeCache.txt 不 clean-first、
    # 或重配@65001 之后在 936 里 clean-first，都会让「认证变绿、产物仍是旧的」（EVIDENCE (l)(s)）。
    # 「可复制」那一行在运行时必须是单行（否则复制即失效），故源码用多段拼接、每段 < 120 字符。
    # <build> / <src> / <原有 -D 参数> 保持占位符原样：正文必须与目录无关，否则 A/B 两段的
    # 「逐字相同」会被路径长度破坏（V8 的判定口径）；具体目录写在抛错的第一行「失败原因」里。
    $copyable = '  cmd /c "chcp 65001 >nul && del /q <build>\CMakeCache.txt && cmake -S <src> -B <build> ' +
        '-G Ninja <原有 -D 参数> && cmake --build <build> --clean-first"'
    $lines = @(
        '修复动作（一条，三步缺一不可、顺序不可换；A/B 两类失败都用这一条）：',
        '  ① 删除 <build>\CMakeCache.txt',
        '  ② 在 65001 下重新配置（必须照抄原有 -D 参数；删缓存会丢掉 CMAKE_BUILD_TYPE 等全部缓存选项）',
        '  ③ 在同一个 65001 环境内执行 cmake --build <build> --clean-first',
        '',
        '可复制（三步串在同一个 cmd 进程里，因此码页相同、顺序不可插断）：',
        $copyable,
        '',
        '不要做（实测都会让「认证变绿、产物仍是旧的」）：',
        '  - 只删 CMakeCache.txt + 重配，不 clean-first',
        '  - 只删 <build>\CMakeFiles\<版本>\ 这一个子目录（认证会通过，产物修不好）',
        '  - 重配@65001 之后在 936 控制台里 clean-first（第三步必须与第二步在同一个 65001 环境内）',
        '  - 反过来把 clean-first 提到删缓存之前（顺序不可换）',
        '',
        '本判据只校验「configure 与 build 同一码页」这个前提，不判断已有 .obj 是何时、在哪个码页下编出来的。',
        '对来路不明的历史构建目录，请直接执行上面这条动作，不要先观察它「看起来是否正常」。'
    )
    return ($lines -join [Environment]::NewLine)
}

function Assert-BuildDirCodePageConsistent
{
    # 判据 B（硬失败闸）：构建目录的码页自洽认证。configure 成功后**无条件**执行 —— 没有
    # 「目录已存在才认证」这类分支：它比的是「本次 configure 刚写出的 rules.ninja 前缀」与
    # 「按判据 A 读回的码页重编码的缓存值」，全新目录与历史目录语义完全相同。
    # 2026-12-03：它只证明「configure 子进程确实继承了判据 A 读回的那个码页」，**不校验**
    # 已有 .obj 是何时、在哪个码页下编出来的 ⇒ C 类（configure@65001 + build@936）两步全 PASS
    # 却产物全旧；C 类由统一动作文案末尾两句覆盖，不是本判据的职责。
    param([Parameter(Mandatory)][string]$BuildDir, [Parameter(Mandatory)][int]$ActiveCodePage)

    $cmakeFiles = Join-Path $BuildDir 'CMakeFiles'
    if (-not (Test-Path -LiteralPath $cmakeFiles -PathType Container))
    {
        throw ('构建目录的代码页认证无法进行：找不到 ' + $cmakeFiles +
            '（configure 未真正完成，或生成器不是 Ninja）。')
    }
    # <版本> 目录：CMakeFiles 下唯一匹配 ^\d+(\.\d+)+$ 的目录；0 个或多个都抛错，不猜。
    $versionDirs = @(Get-ChildItem -LiteralPath $cmakeFiles -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^\d+(\.\d+)+$' })
    if ($versionDirs.Count -ne 1)
    {
        throw ('构建目录的代码页认证无法进行：' + $cmakeFiles + ' 下匹配版本号形态的目录有 ' +
            [string]$versionDirs.Count + ' 个（要求恰好 1 个，不猜）。')
    }
    $cacheFile = Join-Path $versionDirs[0].FullName 'CMakeCXXCompiler.cmake'
    if (-not (Test-Path -LiteralPath $cacheFile -PathType Leaf))
    {
        throw ('构建目录的代码页认证无法进行：缺少 ' + $cacheFile + '。')
    }

    # 第一步（可识别性）：**必须显式按 UTF-8 读**。该文件恒为 UTF-8，与 configure 时的控制台码页无关。
    # 2026-12-03 实测（PS 5.1，Default 码页 936）：Get-Content 默认读法会把健康目录读成 14 字符
    # mojibake 并判 REJECT；而 14 正好是真实双重编码目录的签名，假失败无法与真故障区分。
    $text = [IO.File]::ReadAllText($cacheFile, [Text.Encoding]::UTF8)
    $match = [regex]::Match($text, 'set\(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "([^"]*)"\)')
    if (-not $match.Success)
    {
        throw ('构建目录的代码页认证无法进行：' + $cacheFile +
            ' 里没有 set(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "...") 行。')
    }
    $cacheValue = $match.Groups[1].Value
    $trimmed = $cacheValue.TrimEnd()
    # 用 -ceq（区分大小写）：Note: / note: 的差异说明该值不是 cl 的原样输出。
    $recognized = ($trimmed -ceq '注意: 包含文件:') -or ($trimmed -ceq 'Note: including file:')
    if (-not $recognized)
    {
        # A 类：损失性码页折成问号串（437）与双重编码（mojibake）都走这一条文案。
        $reason = 'A 类（目录 ' + $BuildDir + '）：缓存里的依赖前缀不可识别（值长度 ' +
            [string]$cacheValue.Length + '，既不是「注意: 包含文件:」也不是「Note: including file:」）。'
        throw ('构建目录的代码页认证未通过：' + $reason + [Environment]::NewLine +
            [Environment]::NewLine + (Get-BuildDirCodePageFixText))
    }

    # 第二步（配套性）：用**未 TrimEnd** 的 $cacheValue 重编码 —— rules.ninja 的前缀自带两个尾随空格。
    $expected = [Text.Encoding]::GetEncoding($ActiveCodePage).GetBytes($cacheValue)
    $rulesFile = Join-Path $cmakeFiles 'rules.ninja'
    if (-not (Test-Path -LiteralPath $rulesFile -PathType Leaf))
    {
        # 注意顺序：只有第一步 PASS 之后才检查它。第一步已 REJECT 时按 A 类处理，不报缺文件。
        throw ('构建目录的代码页认证无法进行：第一步已通过，但缺少 ' + $rulesFile +
            '（configure 未真正完成，或生成器不是 Ninja）。')
    }
    $rulesBytes = [IO.File]::ReadAllBytes($rulesFile)
    $marker = [Text.Encoding]::ASCII.GetBytes('msvc_deps_prefix = ')
    $markerAt = -1
    for ($i = 0; $i -le ($rulesBytes.Length - $marker.Length); $i++)
    {
        $hit = $true
        for ($j = 0; $j -lt $marker.Length; $j++)
        {
            if ($rulesBytes[$i + $j] -ne $marker[$j])
            {
                $hit = $false
                break
            }
        }
        if ($hit)
        {
            $markerAt = $i
            break
        }
    }
    if ($markerAt -lt 0)
    {
        throw ('构建目录的代码页认证无法进行：' + $rulesFile + ' 里没有 msvc_deps_prefix = 行。')
    }
    $start = $markerAt + $marker.Length
    $end = $start
    while ($end -lt $rulesBytes.Length -and $rulesBytes[$end] -ne 13 -and $rulesBytes[$end] -ne 10)
    {
        $end++
    }
    $actual = New-Object byte[] ($end - $start)
    [Array]::Copy($rulesBytes, $start, $actual, 0, ($end - $start))
    # 逐字节比较：两侧都解码成字符串再比，会把「字节不同但解码相同」的差异吃掉。
    $equal = ($expected.Length -eq $actual.Length)
    if ($equal)
    {
        for ($k = 0; $k -lt $expected.Length; $k++)
        {
            if ($expected[$k] -ne $actual[$k])
            {
                $equal = $false
                break
            }
        }
    }
    if (-not $equal)
    {
        # B 类：缓存前缀按当前码页重编码后与 rules.ninja 的 msvc_deps_prefix 不等。
        $reason = 'B 类（目录 ' + $BuildDir + '）：缓存前缀按当前码页（' + [string]$ActiveCodePage +
            '）重编码后与 rules.ninja 的 msvc_deps_prefix 不等（期望 ' + [string]$expected.Length +
            ' 字节，实际 ' + [string]$actual.Length + ' 字节）。'
        throw ('构建目录的代码页认证未通过：' + $reason + [Environment]::NewLine +
            [Environment]::NewLine + (Get-BuildDirCodePageFixText))
    }
}

function Invoke-Cmake {
    param([string[]]$Arguments, [string]$CertifyBuildDir)
    $cmake = Get-Command cmake.exe -ErrorAction SilentlyContinue
    $cmakePath = if ($null -ne $cmake) { $cmake.Path } else { $null }
    $visualStudioPath = $null
    if ($null -eq $cmakePath) {
        $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
            $visualStudioPath = & $vswhere -latest -products * -property installationPath
            $candidate = Join-Path $visualStudioPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
            if (Test-Path -LiteralPath $candidate -PathType Leaf) { $cmakePath = $candidate }
        }
    }
    if ($null -eq $cmakePath) { throw '没有找到 CMake。' }
    # Ninja 生成器 + cl 直连依赖 VC 工具链环境（LIB/INCLUDE）——若当前进程未初始化
    # （如从普通 PowerShell 直接运行），先导入 vcvars64.bat 的变量再调用 cmake/ninja。
    if ([string]::IsNullOrWhiteSpace($env:LIB)) {
        if ([string]::IsNullOrWhiteSpace($visualStudioPath)) {
            $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
            if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
                $visualStudioPath = & $vswhere -latest -products * -property installationPath
            }
        }
        $vcvars = Join-Path $visualStudioPath 'VC\Auxiliary\Build\vcvars64.bat'
        if (Test-Path -LiteralPath $vcvars -PathType Leaf) {
            $envSnapshot = & cmd.exe /c "`"$vcvars`" >nul 2>&1 && set"
            foreach ($line in $envSnapshot) {
                if ($line -match '^([^=]+)=(.*)$') {
                    try { Set-Item -Path "Env:$($matches[1])" -Value $matches[2] } catch { }
                }
            }
        }
        else {
            throw "缺少 VC 工具链环境且未找到 vcvars64.bat: $vcvars"
        }
    }
    $activeCodePage = Set-ConsoleCodePage65001
    # configure 调用必须显式指明要认证哪个目录：从 Arguments 里猜 -B 的值太脆，
    # 而「忘了传」若被静默放过，认证就会在最常见的路径上消失。故 fail-closed。
    if (($Arguments -contains '-S') -and [string]::IsNullOrWhiteSpace($CertifyBuildDir))
    {
        throw 'configure 调用必须给出 -CertifyBuildDir（构建目录码页认证的落点）。'
    }
    # $LASTEXITCODE 的时序是隐式契约：下面这条 cmake 与再下面那条检查之间**不得**插入任何原生命令。
    # Set-ConsoleCodePage65001 里的两个 cmd.exe 会把 $LASTEXITCODE 刷成 0（实测 4242 → 0），
    # 它在上方调用，所以 cmake 的退出码能存活到检查处；若将来把判据 A 挪到 cmake 之后、
    # 或在此处加别的原生命令，失败的 cmake 会被判成成功。
    & $cmakePath @Arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "CMake 命令失败: $($Arguments -join ' ')" }
    if (-not [string]::IsNullOrWhiteSpace($CertifyBuildDir))
    {
        Assert-BuildDirCodePageConsistent -BuildDir $CertifyBuildDir -ActiveCodePage $activeCodePage
    }
}

function Build-PackageComponents {
    # VS 18 的 MSBuild 编译器检测与 CMake 4.3 不兼容（最小项目也复现
    # "compiler identification unknown"），改用 Ninja 生成器（cl 直连，不依赖 MSBuild）。
    Invoke-Cmake @('-S', (Join-Path $root 'Dx11FsrBridge'), '-B', $bridgeBuild, '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=$Configuration",
        '-DDX11FSRBRIDGE_RELEASE_RUNTIME=ON',
        '-DDX11FSRBRIDGE_ENABLE_FSR2_TRANSLATION_EXPERIMENTAL=ON',
        '-DDX11FSRBRIDGE_DIAGNOSTICS=OFF',
        '-DDX11FSRBRIDGE_FORCE_NGX_RELEASE=OFF',
        '-DDX11FSRBRIDGE_TJ_TRACE_PROBE=OFF',
        '-DDX11FSRBRIDGE_ENABLE_NGX=ON'
    ) -CertifyBuildDir $bridgeBuild
    Invoke-Cmake @('--build', $bridgeBuild)
    Invoke-Cmake @('-S', (Join-Path $root 'AntiPlayerMosaic'), '-B', $antiBuild, '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=$Configuration") -CertifyBuildDir $antiBuild
    Invoke-Cmake @('--build', $antiBuild)
    Invoke-Cmake @('-S', $tloaderSource, '-B', $tloaderBuild, '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=$Configuration") -CertifyBuildDir $tloaderBuild
    Invoke-Cmake @('--build', $tloaderBuild)

    $script:bridgeDll = Get-ChildItem -LiteralPath $bridgeBuild -Recurse -File -Filter 'Dx11FsrBridge.dll' |
        Select-Object -First 1 -ExpandProperty FullName
    $script:antiDll = Get-ChildItem -LiteralPath $antiBuild -Recurse -File -Filter 'AntiPlayerMosaic.dll' |
        Select-Object -First 1 -ExpandProperty FullName
    $script:tloaderDll = Get-ChildItem -LiteralPath $tloaderBuild -Recurse -File -Filter 'TextureLoader.dll' |
        Select-Object -First 1 -ExpandProperty FullName
    if ([string]::IsNullOrWhiteSpace($script:bridgeDll) -or [string]::IsNullOrWhiteSpace($script:antiDll) -or
        [string]::IsNullOrWhiteSpace($script:tloaderDll)) {
        throw 'CMake 未生成必要的 FPS Unlock 包 DLL。'
    }
    # 编译产物**就地处签**：这样 build 目录里的 DLL（部署脚本会直接取用）与之后拷进 stage
    # 的那份是同一批字节，不会出现"包里有签名、部署目录里没有"的半状态。
    Invoke-ReleaseSigning -Paths @($script:bridgeDll, $script:antiDll, $script:tloaderDll)
}

function Remove-BuildOutputPath {
    # 删除一个产物路径（文件或目录）。返回 $null 表示已删除或本就不存在；
    # 返回错误说明字符串表示删除失败（调用方决定是抛错还是告警）——不静默吞掉失败。
    param([Parameter(Mandatory)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    try {
        Remove-Item -LiteralPath $Path -Recurse -Force -ErrorAction Stop
        return $null
    }
    catch {
        return ("{0} — {1}" -f $Path, $_.Exception.Message)
    }
}

function Remove-DistArtifacts {
    # 规则①：每次运行（编译前）按模式删除 dist 下本流程产生的产物与中间 stage 目录。
    # 幂等：目录/文件不存在时跳过；连续运行不会报错。
    # 失败即中止并列出全部失败项 + 可操作提示（绝不静默跳过）。
    param([Parameter(Mandatory)][string]$DistPath)

    New-Item -ItemType Directory -Path $DistPath -Force | Out-Null
    $targets = [Collections.Generic.Dictionary[string, string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($pattern in $script:distArtifactPatterns) {
        foreach ($item in @(Get-ChildItem -LiteralPath $DistPath -Force -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -like $pattern })) {
            $targets[$item.FullName] = $item.FullName
        }
    }
    foreach ($name in $script:distOwnedDirectories) {
        $owned = Join-Path $DistPath $name
        if (Test-Path -LiteralPath $owned) { $targets[$owned] = $owned }
    }

    $failures = [Collections.Generic.List[string]]::new()
    foreach ($path in @($targets.Values | Sort-Object)) {
        $removeFailure = Remove-BuildOutputPath -Path $path
        if ($null -ne $removeFailure) { $failures.Add($removeFailure) }
        else { Write-Host "  已清理 $path" -ForegroundColor DarkGray }
    }
    if ($failures.Count -gt 0) {
        throw ("打包产物清理失败，共 $($failures.Count) 项（未静默跳过）：" +
            [Environment]::NewLine + ($failures -join [Environment]::NewLine) +
            [Environment]::NewLine + $script:cleanupFailureHint)
    }
    Write-Host "打包产物清理完成：已删除 $($targets.Count) 项旧产物 / 中间目录。" -ForegroundColor Cyan
}

function Reset-Stage {
    param([string]$Path)
    $distRoot = [IO.Path]::GetFullPath($dist).TrimEnd('\') + '\'
    $fullPath = [IO.Path]::GetFullPath($Path)
    if (-not $fullPath.StartsWith($distRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "构建目录不在 dist 下: $fullPath"
    }
    # 规则①：重建前必须先删掉旧 stage（幂等：不存在则跳过；删不掉则报错中止）
    $removeFailure = Remove-BuildOutputPath -Path $fullPath
    if ($null -ne $removeFailure) {
        throw ("中间 stage 目录清理失败：$removeFailure" + [Environment]::NewLine + $script:cleanupFailureHint)
    }
    New-Item -ItemType Directory -Path $fullPath -Force | Out-Null
}

function Copy-DirectoryContents {
    param([string]$Source, [string]$Destination)
    New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    Get-ChildItem -LiteralPath $Source -Force | Copy-Item -Destination $Destination -Recurse -Force
}

function Remove-NonBundledReShadeEffects {
    param([string]$ReShadeDirectory)
    $shaderRoot = Join-Path $ReShadeDirectory 'reshade-shaders'
    foreach ($name in @('Shaders', 'Textures')) {
        $path = Join-Path $shaderRoot $name
        if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
        New-Item -ItemType Directory -Path $path -Force | Out-Null
    }
    foreach ($pattern in @('LICENSE-ReShade_HDR_shaders-*', 'NOTICE-ReShade_HDR_shaders.txt', 'LICENSE-SweetFX-*', 'NOTICE-Downloaded-Upstream-Sources.txt')) {
        Get-ChildItem -LiteralPath $shaderRoot -File -Filter $pattern -ErrorAction SilentlyContinue | Remove-Item -Force
    }
}

function Assert-RequiredFiles {
    param([string]$Path, [string[]]$RelativePaths)
    foreach ($relativePath in $RelativePaths) {
        if (-not (Test-Path -LiteralPath (Join-Path $Path $relativePath) -PathType Leaf)) {
            throw "商城包缺少文件: $relativePath"
        }
    }
}

function Assert-CleanPackage {
    param([string]$Path)
    $forbiddenNames = @(
        'amd_fidelityfx_framegeneration_dx12.dll', 'amd_fidelityfx_vk.dll',
        'amd_fidelityfx_upscaler_vk.dll', 'amd_fidelityfx_framegeneration_vk.dll',
        'dlssg_to_fsr3_amd_is_better.dll', 'fakenvapi.dll', 'fakenvapi.ini', 'libxess_fg.dll',
        'nvngx_dlssg.dll', 'nvngx_dlssd.dll'
    )
    $rootFull = [IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
    foreach ($file in Get-ChildItem -LiteralPath $Path -Recurse -File -Force) {
        if ($file.Name -in $forbiddenNames) {
            $fileFull = [IO.Path]::GetFullPath($file.FullName)
            $rel = if ($fileFull.StartsWith($rootFull + '\', [StringComparison]::OrdinalIgnoreCase)) {
                $fileFull.Substring($rootFull.Length + 1).Replace('\', '/')
            } else { $file.Name }
            if ($file.Name -ieq 'nvngx_dlssg.dll' -and $rel -ieq 'payload/NVIDIA/Streamline/nvngx_dlssg.dll') {
                # 白名单：本地发布包 / 商城包内置官方 NVIDIA DLSS-G 运行时，仅允许该精确路径
            }
            else {
                throw "商城包包含禁止文件: $($file.FullName)"
            }
        }
        if ($file.Extension -in @('.log', '.dmp', '.bak')) { throw "商城包包含运行残留: $($file.FullName)" }
    }
}

# 清单 ↔ 包内实物一致性：清单是 GUI 下载校验的唯一期望值来源，包里的文件必须对得上。
function Assert-ManifestMatchesStagedFiles {
    param(
        [Parameter(Mandatory)][string]$Stage,
        [Parameter(Mandatory)][string]$ManifestPath,
        [switch]$RequireStreamline
    )
    if (-not (Test-Path -LiteralPath $ManifestPath -PathType Leaf)) {
        throw "缺少上游版本清单: $ManifestPath（先跑 tools\Update-UpstreamComponents.ps1）"
    }
    $manifest = Get-Content -LiteralPath $ManifestPath -Raw -Encoding UTF8 | ConvertFrom-Json

    if ($null -eq $manifest.dlss -or [string]::IsNullOrWhiteSpace([string]$manifest.dlss.Tag) -or
        [string]::IsNullOrWhiteSpace([string]$manifest.dlss.Asset) -or
        [string]::IsNullOrWhiteSpace([string]$manifest.dlss.ArchiveSha256)) {
        throw '清单 dlss.Tag / dlss.Asset / dlss.ArchiveSha256 不全：GUI 无法锁定并校验 DLSS 下载'
    }
    if ($null -eq $manifest.ffx -or [string]::IsNullOrWhiteSpace([string]$manifest.ffx.DllSha256)) {
        throw '清单缺少 ffx.DllSha256：FFX 运行时无法校验（先跑 tools\Update-UpstreamComponents.ps1 -Component FfxSdk）'
    }
    if ($null -eq $manifest.reshade -or [string]::IsNullOrWhiteSpace([string]$manifest.reshade.SetupUrl) -or
        [string]::IsNullOrWhiteSpace([string]$manifest.reshade.SetupSha256)) {
        throw '清单 reshade.SetupUrl / SetupSha256 不全：GUI 无法锁定并校验 ReShade 下载'
    }

    # Streamline 运行时（10 文件：6 DLL + 4 许可/声明）：仅当清单含 Streamline 或要求 Streamline 时校验；
    # 旧清单 + -GithubOnly（无 Streamline 段）允许跳过整个段落。
    $streamlineProp = $manifest.dlss.PSObject.Properties['Streamline']
    $hasStreamline = ($null -ne $streamlineProp -and $null -ne $streamlineProp.Value)
    if ($RequireStreamline -and -not $hasStreamline) {
        throw '清单缺少 dlss.Streamline：本地发布包/商城包必须记录并校验 Streamline 运行时（先跑 tools\Update-UpstreamComponents.ps1 -Component Dlss）'
    }
    if ($RequireStreamline -or $hasStreamline) {
        $streamline = $streamlineProp.Value
        if ([string]::IsNullOrWhiteSpace([string]$streamline.Tag) -or
            [string]::IsNullOrWhiteSpace([string]$streamline.Asset) -or
            [string]::IsNullOrWhiteSpace([string]$streamline.ArchiveSha256)) {
            throw '清单 dlss.Streamline.Tag / Asset / ArchiveSha256 不全'
        }
        $expectedStreamlineNames = @(
            'sl.interposer.dll', 'sl.common.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll', 'nvngx_dlssg.dll',
            'Streamline-LICENSE.txt', 'Streamline-3rd-party-licenses.md', 'nvngx_dlss.license.txt', 'reflex.license.txt'
        )
        $streamlineFiles = @($streamline.Files)
        if ($streamlineFiles.Count -ne $expectedStreamlineNames.Count) {
            throw "清单 dlss.Streamline.Files 必须恰好 10 项，实际 $($streamlineFiles.Count) 项"
        }
        $seenStreamlineNames = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($entry in $streamlineFiles) {
            $name = [string]$entry.Name
            $sha = [string]$entry.Sha256
            if ([string]::IsNullOrWhiteSpace($name)) { throw '清单 dlss.Streamline.Files 存在空 Name' }
            if (-not $seenStreamlineNames.Add($name)) { throw "清单 dlss.Streamline.Files 存在重复文件名: $name" }
            if ([string]::IsNullOrWhiteSpace($sha)) { throw "清单 dlss.Streamline.Files 中 $name 缺少 Sha256" }
            if ($name -notin $expectedStreamlineNames) { throw "清单 dlss.Streamline.Files 含未知文件名: $name" }
            $rel = 'payload\NVIDIA\Streamline\' + $name
            $target = Join-Path $Stage $rel
            if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
                if ($RequireStreamline) { throw "包内缺少 Streamline 运行时文件: $rel" }
                continue
            }
            $actual = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
            if (-not [string]::Equals($actual, $sha, [StringComparison]::OrdinalIgnoreCase)) {
                throw "Streamline 文件 $name 与清单不一致：清单 $sha，实际 $actual"
            }
            Write-Host "  清单一致: Streamline/$name" -ForegroundColor DarkGray
        }
        foreach ($expectedName in $expectedStreamlineNames) {
            if (-not $seenStreamlineNames.Contains($expectedName)) {
                throw "清单 dlss.Streamline.Files 缺少必需文件名: $expectedName"
            }
        }
    }

    $checks = @(
        @{ Rel = 'payload\NVIDIA\DLSS\nvngx_dlss.dll'; Expected = [string]$manifest.dlss.DllSha256; Label = 'DLSS 运行时' },
        @{ Rel = 'payload\ReShade\ReShade64.dll'; Expected = [string]$manifest.reshade.DllSha256; Label = 'ReShade64.dll' },
        @{ Rel = 'payload\AMD\amd_fidelityfx_upscaler_dx12.dll'; Expected = [string]$manifest.ffx.DllSha256; Label = 'FFX 运行时' },
        @{ Rel = 'payload\OptiScaler\amd_fidelityfx_upscaler_dx12.dll'; Expected = [string]$manifest.ffx.DllSha256; Label = 'FFX 运行时（OptiScaler）' },
        @{ Rel = 'payload\FpsUnlocker\unlockfps_nc.exe'; Expected = [string]$manifest.fpsunlock.Sha256; Label = 'FPS Unlocker' }
    )
    foreach ($check in $checks) {
        $target = Join-Path $Stage $check.Rel
        if (-not (Test-Path -LiteralPath $target -PathType Leaf)) { continue }
        if ([string]::IsNullOrWhiteSpace($check.Expected)) {
            throw "$($check.Label)：清单里没有 SHA-256，无法校验包内文件"
        }
        $actual = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
        if (-not [string]::Equals($actual, $check.Expected, [StringComparison]::OrdinalIgnoreCase)) {
            throw "$($check.Label) 与清单不一致：清单 $($check.Expected)，实际 $actual（清单与包内文件不同源）"
        }
        Write-Host "  清单一致: $($check.Label)" -ForegroundColor DarkGray
    }

    if ($null -ne $manifest.optiscaler -and -not [string]::IsNullOrWhiteSpace([string]$manifest.optiscaler.FileVersion)) {
        $optiDll = Join-Path $Stage 'payload\OptiScaler\OptiScaler.dll'
        if (Test-Path -LiteralPath $optiDll -PathType Leaf) {
            $actualVersion = [string](Get-Item -LiteralPath $optiDll).VersionInfo.FileVersion
            if ($actualVersion -notlike "$($manifest.optiscaler.FileVersion)*") {
                throw "OptiScaler.dll 版本与清单不一致：清单 $($manifest.optiscaler.FileVersion)，实际 $actualVersion"
            }
            Write-Host "  清单一致: OptiScaler $actualVersion" -ForegroundColor DarkGray
        }
    }

    # 自有二进制一致性：包内 Bridge/APM/TextureLoader 必须与本次构建产物同字节。
    $ownedChecks = @(
        @{ Rel = 'payload\Bridge\Dx11FsrBridge.dll'; Source = $script:bridgeDll; Label = 'Dx11FsrBridge.dll' },
        @{ Rel = 'payload\AntiPlayerMosaic\AntiPlayerMosaic.dll'; Source = $script:antiDll; Label = 'AntiPlayerMosaic.dll' },
        @{ Rel = 'payload\TextureLoader\TextureLoader.dll'; Source = $script:tloaderDll; Label = 'TextureLoader.dll' }
    )
    foreach ($check in $ownedChecks) {
        if ([string]::IsNullOrWhiteSpace([string]$check.Source)) { continue }
        $target = Join-Path $Stage $check.Rel
        if (-not (Test-Path -LiteralPath $target -PathType Leaf)) { continue }
        $expected = (Get-FileHash -LiteralPath $check.Source -Algorithm SHA256).Hash
        $actual = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
        if (-not [string]::Equals($actual, $expected, [StringComparison]::OrdinalIgnoreCase)) {
            throw "$($check.Label) 与本次构建产物不一致：构建 $expected，包内 $actual"
        }
        Write-Host "  自有产物一致: $($check.Label)" -ForegroundColor DarkGray
    }
}

function New-ZipArchive {
    param([string]$SourceDirectory, [string]$ArchivePath)
    if (Test-Path -LiteralPath $ArchivePath) { Remove-Item -LiteralPath $ArchivePath -Force }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::CreateFromDirectory(
        $SourceDirectory,
        $ArchivePath,
        [IO.Compression.CompressionLevel]::Optimal,
        $false)
}

function Find-SevenZip {
    if (-not [string]::IsNullOrWhiteSpace($SevenZipPath)) {
        if (-not (Test-Path -LiteralPath $SevenZipPath -PathType Leaf)) {
            throw "指定的 7-Zip 路径不存在: $SevenZipPath"
        }
        return (Resolve-Path -LiteralPath $SevenZipPath).Path
    }

    foreach ($commandName in @('7z.exe', '7zz.exe', '7za.exe')) {
        $command = Get-Command $commandName -ErrorAction SilentlyContinue
        if ($null -ne $command) { return $command.Source }
    }

    foreach ($candidate in @(
        (Join-Path $root 'tools\7zip\7z.exe'),
        'C:\Program Files\7-Zip\7z.exe',
        'C:\Program Files (x86)\7-Zip\7z.exe',
        (Join-Path $env:LOCALAPPDATA 'Programs\7-Zip\7z.exe')
    )) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }

    throw '本地 FPS Unlock 包使用 7z 格式。请安装 7-Zip，或使用 -SevenZipPath 指定 7z.exe。'
}

function New-SevenZipArchive {
    param([string]$SourceDirectory, [string]$ArchivePath)
    $sevenZip = Find-SevenZip
    if (Test-Path -LiteralPath $ArchivePath) { Remove-Item -LiteralPath $ArchivePath -Force }

    Push-Location -LiteralPath $SourceDirectory
    try {
        # 固实压缩配合 LZMA2 优先减小本地包体积，便于满足发布渠道的体积限制。
        & $sevenZip a -t7z -mx=9 -m0=lzma2 -ms=on -mmt=on $ArchivePath '.\*' | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "7-Zip 打包失败: $ArchivePath" }
    }
    finally {
        Pop-Location
    }
}

function Assert-PackageSizeLimit {
    param([Parameter(Mandatory)][string]$ArchivePath)
    $limit = [long]100000000
    $size = (Get-Item -LiteralPath $ArchivePath).Length
    if ($size -ge $limit) {
        throw "发布包为 $size bytes，达到或超过 100 MB 体积限制。请进一步精简组件后再发布。"
    }
}

function Prepare-FpsStage {
    param([string]$Stage, [switch]$LocalFull, [Parameter(Mandatory)][string]$Version)
    Reset-Stage -Path $Stage
    # GUI 安装器 + 包根 README（单一事实来源）
    Copy-Item -LiteralPath $guiInstallerExe -Destination (Join-Path $Stage 'GenshinFSRBridgeInstaller.exe') -Force
    Copy-Item -LiteralPath (Join-Path $root 'README.md') -Destination (Join-Path $Stage 'README.md') -Force
    # 主 README 里引用了 assets/readme 的演示图，一起带上，包内看图不会 404
    $readmeAssets = Join-Path $root 'assets\readme'
    if (Test-Path -LiteralPath $readmeAssets -PathType Container) {
        Copy-Item -LiteralPath $readmeAssets -Destination (Join-Path $Stage 'assets\readme') -Recurse -Force
    }
    Copy-Item -LiteralPath (Join-Path $packageAssets 'Feedback.txt') -Destination $Stage -Force
    [IO.File]::WriteAllText((Join-Path $Stage 'Package-Version.txt'), "$Version`r`n", [Text.UTF8Encoding]::new($false))
    # 上游版本基线（GUI 安装器按此下载缺失组件，保持构建基线一致）。
    $upstreamVersions = Join-Path $root 'SharedResources\upstream-versions.json'
    if (Test-Path -LiteralPath $upstreamVersions -PathType Leaf) {
        Copy-Item -LiteralPath $upstreamVersions -Destination (Join-Path $Stage 'upstream-versions.json') -Force
    }
    # FPS Unlocker（MIT 许可，随包分发合规）。UnlockerStub.dll 由 unlockfps 运行时自动生成，不随包。
    # 安装器按 payload\FpsUnlocker\ 原地启动。

    $payload = Join-Path $Stage 'payload'
    $stagePayloadBridge = Join-Path $payload 'Bridge'
    $stagePayloadAnti = Join-Path $payload 'AntiPlayerMosaic'
    $stagePayloadReShade = Join-Path $payload 'ReShade'
    $stagePayloadTextureLoader = Join-Path $payload 'TextureLoader'
    $stageOpti = Join-Path $payload 'OptiScaler'
    $stageAmd = Join-Path $payload 'AMD'
    $stageDefaults = Join-Path $payload 'default_config'
    New-Item -ItemType Directory -Path $payload, $stagePayloadBridge, $stagePayloadAnti, $stagePayloadReShade, $stagePayloadTextureLoader, $stageOpti, $stageAmd, $stageDefaults -Force | Out-Null
    $stageFpsUnlocker = Join-Path $payload 'FpsUnlocker'
    New-Item -ItemType Directory -Path $stageFpsUnlocker -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $unlockerRuntime 'unlockfps_nc.exe') -Destination $stageFpsUnlocker -Force
    Copy-Item -LiteralPath $bridgeDll -Destination (Join-Path $stagePayloadBridge 'Dx11FsrBridge.dll') -Force
    Copy-Item -LiteralPath $bridgePackageConfig -Destination (Join-Path $stagePayloadBridge 'Dx11FsrBridge.ini') -Force
    # Bridge 的编译期依赖里有一份专有许可：NVIDIA NGX SDK 头（third_party\ngx\）。
    # 许可要求随分发对象一并提供许可文本（NVIDIA RTX SDKs License §2.c），故放进模块目录；
    # 与 TextureLoader\licenses\ 同一惯例 —— 外部许可不上移到包根 license\。
    $ngxLicense = Join-Path $root 'Dx11FsrBridge\third_party\ngx\NVIDIA-SDK-LICENSE.txt'
    if (-not (Test-Path -LiteralPath $ngxLicense -PathType Leaf)) {
        throw "缺少 NVIDIA NGX SDK 许可文本: $ngxLicense（third_party\ngx 目录不完整，先跑 tools\Fetch-NgxHeaders.ps1）"
    }
    Copy-Item -LiteralPath $ngxLicense -Destination (Join-Path $stagePayloadBridge 'NVIDIA-NGX-SDK-LICENSE.txt') -Force
    Copy-Item -LiteralPath $antiDll -Destination (Join-Path $stagePayloadAnti 'AntiPlayerMosaic.dll') -Force
    # TextureLoader（纹理/Mod 加载器）：DLL + ini + DirectStorage 运行时 + 空 Mods 目录。
    # 许可文件收进模块目录内 licenses/ 子文件夹（自身 GPL-3.0 许可/溯源 +
    # 内部依赖 DirectStorage MIT/MS 许可文本）。
    # license 集中目录只放"外部单模块"（OptiScaler/ReShade/FPSUnlocker），
    # 自有模块（Bridge/AntiPlayerMosaic/TextureLoader）与项目整体同为 GPL-3.0（根 LICENSE）。
    Copy-Item -LiteralPath $tloaderDll -Destination (Join-Path $stagePayloadTextureLoader 'TextureLoader.dll') -Force
    Copy-Item -LiteralPath ($tloaderConfig) -Destination (Join-Path $stagePayloadTextureLoader 'TextureLoader.ini') -Force
    foreach ($name in @('dstorage.dll', 'dstoragecore.dll')) {
        $source = Join-Path $tloaderBuild $name
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $stagePayloadTextureLoader $name) -Force
        }
    }
    $stageTloaderLicenses = Join-Path $stagePayloadTextureLoader 'licenses'
    New-Item -ItemType Directory -Path $stageTloaderLicenses -Force | Out-Null
    foreach ($name in @('LICENSE.GPL.txt', 'NOTICE.md', 'AUTHORS.txt')) {
        $source = Join-Path $tloaderSource $name
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $stageTloaderLicenses $name) -Force
        }
    }
    foreach ($name in @('LICENSE.txt', 'LICENSE-CODE.txt', 'NOTICES.txt')) {
        $source = Join-Path $tloaderSource "third_party\dstorage\$name"
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $stageTloaderLicenses "DirectStorage-$name") -Force
        }
    }
    New-Item -ItemType Directory -Path (Join-Path $stagePayloadTextureLoader 'Mods') -Force | Out-Null
    # ReShade：本地发布包内置 ReShade64.dll；GitHub 发布包不内置（ReShade 官方指引
    # "Do NOT share the binaries"，由安装器在用户机器上从 reshade.me 官方下载）。
    # 两种包都携带 renodx Add-on（作者书面授权）与 ReShade BSD-3 许可文本。
    if ($LocalFull) {
        Copy-DirectoryContents -Source $reshadeRuntime -Destination $stagePayloadReShade
    }
    else {
        $stageShaderRoot = Join-Path $stagePayloadReShade 'reshade-shaders'
        $stageAddons = Join-Path $stageShaderRoot 'Addons'
        New-Item -ItemType Directory -Path $stageAddons -Force | Out-Null
        foreach ($name in @('renodx-genshin.addon64')) {
            $source = Join-Path $reshadeRuntime "reshade-shaders\Addons\$name"
            if (Test-Path -LiteralPath $source -PathType Leaf) {
                Copy-Item -LiteralPath $source -Destination (Join-Path $stageAddons $name) -Force
            }
        }
        foreach ($name in @('NOTICE-RenoDX-genshin.txt', 'NOTICE-RenoDX-genshin-permission.png')) {
            $source = Join-Path $reshadeRuntime "reshade-shaders\$name"
            if (Test-Path -LiteralPath $source -PathType Leaf) {
                Copy-Item -LiteralPath $source -Destination (Join-Path $stageShaderRoot $name) -Force
            }
        }
        foreach ($name in @('LICENSE-ReShade-BSD-3-Clause.txt')) {
            $source = Join-Path $reshadeRuntime $name
            if (Test-Path -LiteralPath $source -PathType Leaf) {
                Copy-Item -LiteralPath $source -Destination (Join-Path $stagePayloadReShade $name) -Force
            }
        }
    }
    Remove-NonBundledReShadeEffects -ReShadeDirectory $stagePayloadReShade
    Remove-Item -LiteralPath (Join-Path $stagePayloadReShade 'ReShade.ini'), (Join-Path $stagePayloadReShade 'ReShadePreset.ini') -Force -ErrorAction SilentlyContinue
    # 发布包：OptiScaler 运行时全家桶（FFX SDK / XeSS / XeLL / D3D12Core / Licenses）始终内置。
    Copy-DirectoryContents -Source $optiRuntime -Destination $stageOpti
    # OptiScaler 自带的 FFX 运行时不再覆盖：自 0.9.5 起上游随包的副本与 payload\AMD 的 AMD 官方基线
    # 逐字节相同（4.1.2.4555），保留上游原件即可；两者一旦不同源，Assert-ManifestMatchesStagedFiles
    # 对 payload\OptiScaler 的 SHA-256 断言会失败关闭。
    # 桥默认 FSR SDK 路径（Ffx12DllPath 留空时使用 payload\AMD\）。
    Copy-Item -LiteralPath $ffxDll -Destination (Join-Path $stageAmd 'amd_fidelityfx_upscaler_dx12.dll') -Force
    # AMD FFX12 SDK license（FSR4 = FFX API 2.x，从 OptiScaler\Licenses 复制）。
    Copy-Item -LiteralPath (Join-Path $optiRuntime 'Licenses\FidelityFX_v2_LICENSE.md') -Destination (Join-Path $stageAmd 'FidelityFX_v2_LICENSE.md') -Force
    # The package defaults are generated from the exact component resources used in this build.
    Copy-Item -LiteralPath $bridgePackageConfig -Destination (Join-Path $stageDefaults 'Dx11FsrBridge.ini') -Force
    Copy-Item -LiteralPath (Join-Path $optiRuntime 'OptiScaler.ini'), (Join-Path $optiRuntime 'OptiScaler-UpscalingFiles.json') -Destination $stageDefaults -Force
    Copy-Item -LiteralPath (Join-Path $reshadeRuntime 'ReShade.ini'), (Join-Path $reshadeRuntime 'ReShadePreset.ini') -Destination $stageDefaults -Force
    Copy-Item -LiteralPath ($tloaderConfig) -Destination (Join-Path $stageDefaults 'TextureLoader.ini') -Force
    # 版本基线：GUI 的「恢复默认设置」按当前启用的版本目录去找 `default_config\<目录名>.ini`。
    # Bridge 的目录叫 Bridge、模板却叫 Dx11FsrBridge.ini，所以额外存一份同名的；
    # OptiScaler 的目录名与模板名一致（OptiScaler.ini），不需要再复制。
    Copy-Item -LiteralPath (Join-Path $stageDefaults 'Dx11FsrBridge.ini') -Destination (Join-Path $stageDefaults 'Bridge.ini') -Force

    # 外部组件 license 集中到独立 license 文件夹：只放"外部单模块"的 license
    # （OptiScaler/ReShade/FPSUnlocker）；模块内部依赖的 license 留在模块文件夹内
    # （OptiScaler\Licenses；TextureLoader\ 内 DirectStorage-*）；自有模块
    # （Bridge/AntiPlayerMosaic/TextureLoader）与项目整体同为 GPL-3.0（根 LICENSE）。
    $stageLicense = Join-Path $stage 'license'
    New-Item -ItemType Directory -Path $stageLicense -Force | Out-Null
    $licenseSources = @(
        @{ Source = (Join-Path $root 'SharedResources\OptiScaler-LICENSE.txt'); Target = 'OptiScaler-LICENSE.txt' },
        @{ Source = (Join-Path $root 'SharedResources\FpsUnlocker-LICENSE.txt'); Target = 'FPSUnlocker-LICENSE.txt' },
        @{ Source = (Join-Path $reshadeRuntime 'LICENSE-ReShade-BSD-3-Clause.txt'); Target = 'ReShade-LICENSE.txt' }
    )
    foreach ($entry in $licenseSources) {
        if (Test-Path -LiteralPath $entry.Source -PathType Leaf) {
            Copy-Item -LiteralPath $entry.Source -Destination (Join-Path $stageLicense $entry.Target) -Force
        }
    }

    # NVIDIA DLSS Runtime：仅本地发布包内置；GitHub 发布包不内置（安装器首次配置时从
    # NVIDIA 官方 Streamline 发行版下载，分发主体为 NVIDIA 自身，避免第三方分发灰色）。
    if ($LocalFull) {
        $stageNvidia = Join-Path $payload 'NVIDIA\DLSS'
        New-Item -ItemType Directory -Path $stageNvidia -Force | Out-Null
        Copy-Item -LiteralPath (Join-Path $dlssRuntime 'nvngx_dlss.dll') -Destination $stageNvidia -Force
        Copy-Item -LiteralPath (Join-Path $dlssRuntime 'nvngx_dlss.license.txt') -Destination $stageNvidia -Force
    }
    # NVIDIA Streamline Runtime（DLSS-G / Reflex）：仅本地发布包内置（10 文件：6 DLL + 4 许可/声明）。
    if ($LocalFull) {
        $stageNvidiaStreamline = Join-Path $payload 'NVIDIA\Streamline'
        New-Item -ItemType Directory -Path $stageNvidiaStreamline -Force | Out-Null
        foreach ($name in @(
            'sl.interposer.dll', 'sl.common.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll', 'nvngx_dlssg.dll',
            'Streamline-LICENSE.txt', 'Streamline-3rd-party-licenses.md', 'nvngx_dlss.license.txt', 'reflex.license.txt'
        )) {
            $source = Join-Path $dlssStreamlineRuntime $name
            if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
                throw "缺少 Streamline 运行时文件: $source（先跑 tools\Update-UpstreamComponents.ps1 -Component Dlss）"
            }
            Copy-Item -LiteralPath $source -Destination (Join-Path $stageNvidiaStreamline $name) -Force
        }
    }
    else {
        $stageNvidiaStreamline = Join-Path $payload 'NVIDIA\Streamline'
        if (Test-Path -LiteralPath $stageNvidiaStreamline) {
            Remove-Item -LiteralPath $stageNvidiaStreamline -Recurse -Force
        }
    }
}

function Build-FpsPackage {
    param(
        [switch]$LocalFull,
        [Parameter(Mandatory)][string]$Version,
        [ValidateSet('Zip', 'SevenZip')][string]$ArchiveFormat = 'Zip'
    )
    $stageName = if ($LocalFull) { '.fps-full-stage' } else { '.fps-github-stage' }
    $stage = Join-Path $dist $stageName
    Prepare-FpsStage -Stage $stage -LocalFull:$LocalFull -Version $Version
    try {
        # 安装入口：GUI 安装器 = 包根 exe + payload\FpsUnlocker\unlockfps_nc.exe。
        $installerFiles = @('GenshinFSRBridgeInstaller.exe', 'payload\FpsUnlocker\unlockfps_nc.exe')
        $required = @(
            'Feedback.txt', 'Package-Version.txt', 'upstream-versions.json'
        ) + $installerFiles + @(
            'license\OptiScaler-LICENSE.txt', 'license\FPSUnlocker-LICENSE.txt', 'license\ReShade-LICENSE.txt',
            'payload\Bridge\Dx11FsrBridge.dll', 'payload\Bridge\Dx11FsrBridge.ini',
            'payload\Bridge\NVIDIA-NGX-SDK-LICENSE.txt',
            'payload\AntiPlayerMosaic\AntiPlayerMosaic.dll',
            'payload\TextureLoader\TextureLoader.dll', 'payload\TextureLoader\TextureLoader.ini',
            'payload\TextureLoader\dstorage.dll', 'payload\TextureLoader\dstoragecore.dll',
            'payload\TextureLoader\licenses\LICENSE.GPL.txt', 'payload\TextureLoader\licenses\NOTICE.md',
            'payload\TextureLoader\licenses\DirectStorage-LICENSE.txt',
            'payload\TextureLoader\licenses\DirectStorage-LICENSE-CODE.txt',
            'payload\TextureLoader\licenses\DirectStorage-NOTICES.txt',
            'payload\ReShade\reshade-shaders\Addons\renodx-genshin.addon64',
            'payload\ReShade\reshade-shaders\NOTICE-RenoDX-genshin.txt',
            'payload\ReShade\reshade-shaders\NOTICE-RenoDX-genshin-permission.png',
            'payload\default_config\Dx11FsrBridge.ini', 'payload\default_config\OptiScaler.ini',
            'payload\default_config\OptiScaler-UpscalingFiles.json', 'payload\default_config\ReShade.ini',
            'payload\default_config\ReShadePreset.ini', 'payload\default_config\TextureLoader.ini',
            'payload\OptiScaler\OptiScaler.dll',
            'payload\OptiScaler\amd_fidelityfx_dx12.dll', 'payload\OptiScaler\amd_fidelityfx_upscaler_dx12.dll',
            'payload\OptiScaler\libxell.dll', 'payload\OptiScaler\libxess.dll',
            'payload\OptiScaler\libxess_dx11.dll', 'payload\OptiScaler\D3D12_Optiscaler\D3D12Core.dll',
            'payload\AMD\amd_fidelityfx_upscaler_dx12.dll', 'payload\AMD\FidelityFX_v2_LICENSE.md'
        )
        if ($LocalFull) {
            $required += @(
                'payload\ReShade\ReShade64.dll',
                'payload\NVIDIA\DLSS\nvngx_dlss.dll', 'payload\NVIDIA\DLSS\nvngx_dlss.license.txt',
                'payload\NVIDIA\Streamline\sl.interposer.dll', 'payload\NVIDIA\Streamline\sl.common.dll',
                'payload\NVIDIA\Streamline\sl.dlss_g.dll', 'payload\NVIDIA\Streamline\sl.reflex.dll',
                'payload\NVIDIA\Streamline\sl.pcl.dll', 'payload\NVIDIA\Streamline\nvngx_dlssg.dll',
                'payload\NVIDIA\Streamline\Streamline-LICENSE.txt', 'payload\NVIDIA\Streamline\Streamline-3rd-party-licenses.md',
                'payload\NVIDIA\Streamline\nvngx_dlss.license.txt', 'payload\NVIDIA\Streamline\reflex.license.txt'
            )
        }
        else {
            if (Test-Path -LiteralPath (Join-Path $stage 'payload\NVIDIA\Streamline')) {
                throw 'GitHub 发布包不得包含 payload\NVIDIA\Streamline'
            }
        }
        Assert-RequiredFiles -Path $stage -RelativePaths $required
        Assert-ManifestMatchesStagedFiles -Stage $stage -ManifestPath (Join-Path $root 'SharedResources\upstream-versions.json') -RequireStreamline:$LocalFull
        Assert-CleanPackage -Path $stage
        $extension = if ($ArchiveFormat -eq 'SevenZip') { '7z' } else { 'zip' }
        $name = if ($LocalFull) { "原神解帧FSR插件包_v$Version.$extension" } else { "GenshinFSRBridge_v$Version.$extension" }
        $archive = Join-Path $dist $name
        if ($ArchiveFormat -eq 'SevenZip') {
            New-SevenZipArchive -SourceDirectory $stage -ArchivePath $archive
            Assert-PackageSizeLimit -ArchivePath $archive
        }
        else {
            New-ZipArchive -SourceDirectory $stage -ArchivePath $archive
            Assert-PackageSizeLimit -ArchivePath $archive
        }
        return $archive
    }
    finally {
        # 清理中间 stage：失败时告警而非抛错，避免覆盖 finally 之前真正的打包异常。
        $removeFailure = Remove-BuildOutputPath -Path $stage
        if ($null -ne $removeFailure) {
            Write-Warning ("中间 stage 目录未能删除：$removeFailure" + [Environment]::NewLine + $script:cleanupFailureHint)
        }
    }
}

function Assert-FufuInstallerVersionSynced {
    # 2026-12-04（OPEN-ISSUES §12 实机证实后收口）：FufuLauncher 的 `install.write_config`
    # 会**整份重渲染覆盖** `config.ini` —— 写死 `Version` 会把包内新号覆盖回旧号（2.3.1 事故），
    # 省略 `Version` 则会直接把包内 `Version = x.y.z` 删掉（2.5.1 实测证实）。
    # 因此两个 Lua 安装脚本**完全不调用 `install.write_config`**，直接沿用包内自带的 `config.ini`；
    # 本函数断言两件事：
    #   ① 两个 Lua 脚本中不得出现 `install.write_config` 或 `Version = "..."`（防回退）；
    #   ② 包内 `FufuGraphicsPlugin/config.ini` 的 `Version` 必须等于本次包版本（唯一事实源），
    #      且包含 `[TextureLoaderModPath]` 与 `[ResetConfigurations]` 节。
    param([Parameter(Mandatory)][string]$Version)
    foreach ($name in @('Install-FufuPlugin.lua', 'Install-FufuPlugin-Marketplace.lua')) {
        $path = Join-Path $fufuSource $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "缺少 Fufu 安装脚本：$path" }
        $text = [IO.File]::ReadAllText($path)
        if ([regex]::IsMatch($text, '\binstall\.write_config\b')) {
            throw "$name 里出现了 install.write_config：宿主会整份重渲染覆盖包内 config.ini 并抹掉或覆盖 Version，请直接沿用包内 config.ini"
        }
        if ([regex]::IsMatch($text, '(?m)^\s*Version\s*=\s*"')) {
            throw "$name 里出现了 Version = `"x.y.z`"：版本号只允许写在包内 config.ini"
        }
    }
    $configPath = Join-Path $fufuSource 'config.ini'
    if (-not (Test-Path -LiteralPath $configPath -PathType Leaf)) { throw "缺少 Fufu 插件清单：$configPath" }
    $configText = [IO.File]::ReadAllText($configPath)
    $found = [regex]::Match($configText, '(?m)^\s*Version\s*=\s*([0-9][0-9.]*)\s*$')
    if (-not $found.Success) { throw "config.ini 里找不到 Version = x.y.z 行：$configPath" }
    if ($found.Groups[1].Value -ne $Version) {
        throw "config.ini 版本未同步：实际 $($found.Groups[1].Value)，期望 $Version"
    }
    foreach ($sec in @('TextureLoaderModPath', 'ResetConfigurations')) {
        if (-not [regex]::IsMatch($configText, "(?m)^\[$sec\]\s*$")) {
            throw "config.ini 缺少 [$sec] 节：$configPath"
        }
    }
}

function Invoke-ReleaseSigning {
    # 用 scripts\Sign-Binaries.ps1 给**本项目自己编译**的二进制签名，并由该脚本回读校验
    # （签名存在 / 哈希一致 / 签名者指纹匹配 / 时间戳存在）。
    # 不配置证书 ⇒ 不签名，但**只警告一次**：安静的未签名发布包比报错更难发现。
    # 配置了证书 ⇒ 签名失败直接抛错中止（fail-closed），绝不带着未签名产物继续打包。
    param([string[]]$Paths)
    $existing = @($Paths | Where-Object {
        -not [string]::IsNullOrWhiteSpace($_) -and (Test-Path -LiteralPath $_ -PathType Leaf) })
    if ($existing.Count -eq 0) { return }
    if (-not $script:signingEnabled) {
        if (-not $script:signWarned) {
            $script:signWarned = $true
            Write-Host ('未配置代码签名证书：本次产物保持**未签名**（要签：先跑 scripts\New-SigningCertificate.ps1，' +
                '或传 -SignPfx / -SignThumbprint）。') -ForegroundColor Yellow
        }
        return
    }
    $signParams = @{ Paths = $existing; TimestampUrl = $SignTimestampUrl }
    if (-not [string]::IsNullOrWhiteSpace($script:signCert.Thumbprint)) { $signParams['Thumbprint'] = $script:signCert.Thumbprint }
    else { $signParams['Pfx'] = $script:signCert.Pfx }
    & (Join-Path $root 'scripts\Sign-Binaries.ps1') @signParams
}

function Build-FufuMarketplacePackage {
param([Parameter(Mandatory)][string]$Version)
$version = $Version
New-Item -ItemType Directory -Path $dist -Force | Out-Null
# 旧的 FSR-Bridge-Plugin.v*.zip 已由编译前的 Remove-DistArtifacts 按模式清除（规则①），
# 这里不再重复清理（同一套模式只保留一个权威实现）。

Invoke-Cmake @('-S', $fufuSource, '-B', $fufuBuild, '-G', 'Ninja',
    "-DCMAKE_BUILD_TYPE=$Configuration") -CertifyBuildDir $fufuBuild
Invoke-Cmake @('--build', $fufuBuild)
if (-not (Test-Path -LiteralPath $fufuDll -PathType Leaf)) { throw "插件编译输出不存在: $fufuDll" }
if ((Get-Item -LiteralPath $fufuDll).VersionInfo.FileVersion -ne "$version.0") {
    throw "FSR-Bridge-Plugin.dll 版本未同步：实际 $((Get-Item $fufuDll).VersionInfo.FileVersion)，期望 $version.0"
}
Assert-FufuInstallerVersionSynced -Version $version
Invoke-ReleaseSigning -Paths @($fufuDll)

$stage = Join-Path $dist '.fufu-marketplace-stage'
Reset-Stage -Path $stage
try {
    Copy-Item -LiteralPath $fufuDll -Destination (Join-Path $stage 'FSR-Bridge-Plugin.dll') -Force
    Copy-Item -LiteralPath (Join-Path $packageAssets 'Feedback.txt') -Destination $stage -Force
    [IO.File]::WriteAllText((Join-Path $stage 'Package-Version.txt'), "$version`r`n", [Text.UTF8Encoding]::new($false))

    $config = Get-Content -LiteralPath (Join-Path $fufuSource 'config.ini') -Raw -Encoding UTF8
    $config = ([regex]'(?m)^Name\s*=[^\r\n]*').Replace($config, 'Name = 原神FSR2桥接插件', 1)
    $config = ([regex]'(?m)^Developer\s*=[^\r\n]*').Replace($config, 'Developer = シリアCelia', 1)
    $config = ([regex]'(?m)^Version\s*=[^\r\n]*').Replace($config, "Version = $version", 1)
    [IO.File]::WriteAllText((Join-Path $stage 'config.ini'), $config, [Text.UTF8Encoding]::new($false))

    $payload = Join-Path $stage 'payload'
    $bridge = Join-Path $payload 'Bridge'
    $opti = Join-Path $payload 'OptiScaler'
    $amd = Join-Path $payload 'AMD'
    $nvidia = Join-Path $payload 'NVIDIA\DLSS'
    $nvidiaStreamline = Join-Path $payload 'NVIDIA\Streamline'
    $reshade = Join-Path $payload 'ReShade'
    $textureLoader = Join-Path $payload 'TextureLoader'
    $defaults = Join-Path $payload 'default_config'

    New-Item -ItemType Directory -Path $bridge, $opti, $amd, $nvidia, $nvidiaStreamline, $reshade, $textureLoader, $defaults -Force | Out-Null
    Copy-Item -LiteralPath $bridgeDll -Destination (Join-Path $bridge 'Dx11FsrBridge.dll') -Force
    Copy-Item -LiteralPath $bridgePackageConfig -Destination (Join-Path $bridge 'Dx11FsrBridge.ini') -Force
    # NVIDIA RTX SDKs License §2.c：分发对象须随附许可文本（NGX SDK 头是桥的编译期依赖）。
    # 与 FPS 包同一规则；此前只加进了 FPS 包的 required 列表与复制流程，商城包漏了复制，
    # 于是 2.5.0 首次打包在 Assert-RequiredFiles 处失败（缺 payload\Bridge\NVIDIA-NGX-SDK-LICENSE.txt）。
    $ngxLicense = Join-Path $root 'Dx11FsrBridge\third_party\ngx\NVIDIA-SDK-LICENSE.txt'
    if (-not (Test-Path -LiteralPath $ngxLicense -PathType Leaf)) {
        throw "缺少 NVIDIA NGX SDK 许可文本: $ngxLicense（third_party\ngx 目录不完整，先跑 tools\Fetch-NgxHeaders.ps1）"
    }
    Copy-Item -LiteralPath $ngxLicense -Destination (Join-Path $bridge 'NVIDIA-NGX-SDK-LICENSE.txt') -Force
    Copy-DirectoryContents -Source $optiRuntime -Destination $opti
    # 芙芙包的 OptiScaler 同样保留上游自带的 FFX 运行时（与 AMD 官方基线同源，见上方说明）。
    Copy-Item -LiteralPath $ffxDll -Destination (Join-Path $amd 'amd_fidelityfx_upscaler_dx12.dll') -Force
    # AMD FFX12 SDK license（FSR4 = FFX API 2.x，从 OptiScaler\Licenses 复制）。
    Copy-Item -LiteralPath (Join-Path $optiRuntime 'Licenses\FidelityFX_v2_LICENSE.md') -Destination (Join-Path $amd 'FidelityFX_v2_LICENSE.md') -Force
    Copy-Item -LiteralPath (Join-Path $dlssRuntime 'nvngx_dlss.dll') -Destination $nvidia -Force
    Copy-Item -LiteralPath (Join-Path $dlssRuntime 'nvngx_dlss.license.txt') -Destination $nvidia -Force
    foreach ($name in @(
        'sl.interposer.dll', 'sl.common.dll', 'sl.dlss_g.dll', 'sl.reflex.dll', 'sl.pcl.dll', 'nvngx_dlssg.dll',
        'Streamline-LICENSE.txt', 'Streamline-3rd-party-licenses.md', 'nvngx_dlss.license.txt', 'reflex.license.txt'
    )) {
        $source = Join-Path $dlssStreamlineRuntime $name
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            throw "缺少 Streamline 运行时文件: $source（先跑 tools\Update-UpstreamComponents.ps1 -Component Dlss）"
        }
        Copy-Item -LiteralPath $source -Destination (Join-Path $nvidiaStreamline $name) -Force
    }
    Copy-DirectoryContents -Source $reshadeRuntime -Destination $reshade
    Remove-NonBundledReShadeEffects -ReShadeDirectory $reshade
    # TextureLoader（纹理/Mod 加载器）；许可收进模块内 licenses/ 子文件夹
    Copy-Item -LiteralPath $tloaderDll -Destination (Join-Path $textureLoader 'TextureLoader.dll') -Force
    Copy-Item -LiteralPath ($tloaderConfig) -Destination (Join-Path $textureLoader 'TextureLoader.ini') -Force
    foreach ($name in @('dstorage.dll', 'dstoragecore.dll')) {
        $source = Join-Path $tloaderBuild $name
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $textureLoader $name) -Force
        }
    }
    $textureLoaderLicenses = Join-Path $textureLoader 'licenses'
    New-Item -ItemType Directory -Path $textureLoaderLicenses -Force | Out-Null
    foreach ($name in @('LICENSE.GPL.txt', 'NOTICE.md', 'AUTHORS.txt')) {
        $source = Join-Path $tloaderSource $name
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $textureLoaderLicenses $name) -Force
        }
    }
    foreach ($name in @('LICENSE.txt', 'LICENSE-CODE.txt', 'NOTICES.txt')) {
        $source = Join-Path $tloaderSource "third_party\dstorage\$name"
        if (Test-Path -LiteralPath $source -PathType Leaf) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $textureLoaderLicenses "DirectStorage-$name") -Force
        }
    }
    New-Item -ItemType Directory -Path (Join-Path $textureLoader 'Mods') -Force | Out-Null
    Copy-Item -LiteralPath $bridgePackageConfig -Destination (Join-Path $defaults 'Dx11FsrBridge.ini') -Force
    Copy-Item -LiteralPath (Join-Path $optiRuntime 'OptiScaler.ini'), (Join-Path $optiRuntime 'OptiScaler-UpscalingFiles.json') -Destination $defaults -Force
    Copy-Item -LiteralPath (Join-Path $reshadeRuntime 'ReShade.ini'), (Join-Path $reshadeRuntime 'ReShadePreset.ini') -Destination $defaults -Force
    Copy-Item -LiteralPath ($tloaderConfig) -Destination (Join-Path $defaults 'TextureLoader.ini') -Force
    Remove-Item -LiteralPath (Join-Path $reshade 'ReShade.ini'), (Join-Path $reshade 'ReShadePreset.ini') -Force -ErrorAction SilentlyContinue

    # 外部组件 license 集中（同 FPS 包：只放外部单模块的 license）
    $stageLicense = Join-Path $stage 'license'
    New-Item -ItemType Directory -Path $stageLicense -Force | Out-Null
    $licenseSources = @(
        @{ Source = (Join-Path $root 'SharedResources\OptiScaler-LICENSE.txt'); Target = 'OptiScaler-LICENSE.txt' },
        @{ Source = (Join-Path $root 'SharedResources\FpsUnlocker-LICENSE.txt'); Target = 'FPSUnlocker-LICENSE.txt' },
        @{ Source = (Join-Path $reshadeRuntime 'LICENSE-ReShade-BSD-3-Clause.txt'); Target = 'ReShade-LICENSE.txt' }
    )
    foreach ($entry in $licenseSources) {
        if (Test-Path -LiteralPath $entry.Source -PathType Leaf) {
            Copy-Item -LiteralPath $entry.Source -Destination (Join-Path $stageLicense $entry.Target) -Force
        }
    }

    Assert-RequiredFiles -Path $stage -RelativePaths @(
        'FSR-Bridge-Plugin.dll', 'config.ini', 'Feedback.txt', 'Package-Version.txt',
        'license\OptiScaler-LICENSE.txt', 'license\FPSUnlocker-LICENSE.txt', 'license\ReShade-LICENSE.txt',
        'payload\Bridge\Dx11FsrBridge.dll', 'payload\Bridge\Dx11FsrBridge.ini',
        'payload\Bridge\NVIDIA-NGX-SDK-LICENSE.txt',
        'payload\OptiScaler\OptiScaler.dll', 'payload\OptiScaler\amd_fidelityfx_dx12.dll',
        'payload\OptiScaler\amd_fidelityfx_upscaler_dx12.dll', 'payload\OptiScaler\libxell.dll',
        'payload\OptiScaler\libxess.dll', 'payload\OptiScaler\libxess_dx11.dll',
        'payload\OptiScaler\D3D12_Optiscaler\D3D12Core.dll',
        'payload\AMD\amd_fidelityfx_upscaler_dx12.dll', 'payload\AMD\FidelityFX_v2_LICENSE.md',
        'payload\NVIDIA\DLSS\nvngx_dlss.dll', 'payload\NVIDIA\DLSS\nvngx_dlss.license.txt',
        'payload\NVIDIA\Streamline\sl.interposer.dll', 'payload\NVIDIA\Streamline\sl.common.dll',
        'payload\NVIDIA\Streamline\sl.dlss_g.dll', 'payload\NVIDIA\Streamline\sl.reflex.dll',
        'payload\NVIDIA\Streamline\sl.pcl.dll', 'payload\NVIDIA\Streamline\nvngx_dlssg.dll',
        'payload\NVIDIA\Streamline\Streamline-LICENSE.txt', 'payload\NVIDIA\Streamline\Streamline-3rd-party-licenses.md',
        'payload\NVIDIA\Streamline\nvngx_dlss.license.txt', 'payload\NVIDIA\Streamline\reflex.license.txt',
        'payload\TextureLoader\TextureLoader.dll', 'payload\TextureLoader\TextureLoader.ini',
        'payload\TextureLoader\dstorage.dll', 'payload\TextureLoader\dstoragecore.dll',
        'payload\TextureLoader\licenses\LICENSE.GPL.txt', 'payload\TextureLoader\licenses\NOTICE.md',
        'payload\TextureLoader\licenses\DirectStorage-LICENSE.txt',
        'payload\TextureLoader\licenses\DirectStorage-LICENSE-CODE.txt',
        'payload\TextureLoader\licenses\DirectStorage-NOTICES.txt',
        'payload\ReShade\ReShade64.dll', 'payload\ReShade\reshade-shaders\Addons\renodx-genshin.addon64',
        'payload\ReShade\reshade-shaders\NOTICE-RenoDX-genshin.txt',
        'payload\ReShade\reshade-shaders\NOTICE-RenoDX-genshin-permission.png',
        'payload\default_config\Dx11FsrBridge.ini', 'payload\default_config\OptiScaler.ini',
        'payload\default_config\OptiScaler-UpscalingFiles.json', 'payload\default_config\ReShade.ini',
        'payload\default_config\ReShadePreset.ini', 'payload\default_config\TextureLoader.ini'
    )
    Assert-ManifestMatchesStagedFiles -Stage $stage -ManifestPath (Join-Path $root 'SharedResources\upstream-versions.json') -RequireStreamline
    Assert-CleanPackage -Path $stage

    $archive = Join-Path $dist "FSR-Bridge-Plugin.v$version.zip"
    New-ZipArchive -SourceDirectory $stage -ArchivePath $archive
    Assert-PackageSizeLimit -ArchivePath $archive
    $item = Get-Item -LiteralPath $archive
    Write-Host ''
    Write-Host 'FufuLauncher 官方商城包构建完成。' -ForegroundColor Green
    Write-Host "$($item.Name)  $($item.Length) bytes  SHA256=$((Get-FileHash $archive -Algorithm SHA256).Hash)"
}
finally {
    # 清理中间 stage：失败时告警而非抛错，避免覆盖 finally 之前真正的打包异常。
    $removeFailure = Remove-BuildOutputPath -Path $stage
    if ($null -ne $removeFailure) {
        Write-Warning ("中间 stage 目录未能删除：$removeFailure" + [Environment]::NewLine + $script:cleanupFailureHint)
    }
}

return (Join-Path $dist "FSR-Bridge-Plugin.v$version.zip")
}

if ($FetchUpstream) {
    Write-Host '正在更新上游组件（构建基线）...' -ForegroundColor Cyan
    & (Join-Path $root 'tools\Update-UpstreamComponents.ps1') -WorkspaceRoot $root
    if ($LASTEXITCODE -ne 0) { throw '上游组件更新失败。' }
}

# 规则①：**编译前**先清掉本流程会产生的 dist 产物与中间 stage 目录（按模式，见
# Remove-DistArtifacts）。放在编译之前有两个好处：清理逻辑不再依赖编译产物的版本号；
# 产物被占用时会立刻报错，不会先花时间编译再失败。
Remove-DistArtifacts -DistPath $dist

Build-PackageComponents

# GUI 安装器是外部产物（Installer\app\build-app.ps1 生成），打包前就地处签：之后进 stage 的副本即带签名。
Invoke-ReleaseSigning -Paths @($guiInstallerExe)

# TextureLoader.ini 的**唯一权威源**在组件源码目录 `TextureLoader\TextureLoader.ini`
# （见上方 $tloaderConfig 与 4 处 Copy-Item）—— 与 Bridge 的做法一致：
# Bridge 的权威源是 `Dx11FsrBridge\Dx11FsrBridge.package.ini`，`SharedResources` 下不留副本。
# 2026-09-19：原先 `SharedResources\TextureLoader\runtime\` 另有一份同名副本，已删除
# 并统一到源码目录（此前两份独立维护 → 漂移后改源码那份不影响打包，属静默失效）。
# 这里做存在性断言，避免"打包时才发现模板缺失"。
if (-not (Test-Path -LiteralPath $tloaderConfig -PathType Leaf)) {
    throw "缺少 TextureLoader.ini 权威源：$tloaderConfig"
}

# 上游版本一致性由 tools\Update-UpstreamComponents.ps1 保证（官方包 SHA-256 校验 + versions.json 记录 FileVersion）。
$version = Get-BridgeVersion
# 产物清理已在编译前由 Remove-DistArtifacts 完成（规则①）。旧实现是这里的一段
# 列死文件名的清理循环：它漏掉了 `dist\GenshinFSRBridge_v*`（GitHub 包及其解压目录）
# 与 stage 目录模式，导致旧版本包被永久留在 dist 中（有误发风险）。
# 不要把清理挪回这里：清理放在编译前，不依赖编译产物版本号，且产物被占用时能早失败。

$localArchive = $null
$fufuArchive = $null
if (-not $GithubOnly) {
    # 本地发布包：内置全部组件（含 NVIDIA DLSS Runtime 与 ReShade64.dll）。
    $localArchive = Build-FpsPackage -Version $version -LocalFull -ArchiveFormat SevenZip
    $fufuArchive = Build-FufuMarketplacePackage -Version $version
}

# GitHub 发布包：组件齐全但不内置 NVIDIA DLSS 与 ReShade64.dll（两者分发均为灰色地带：
# DLSS 由安装器从 NVIDIA 官方 Streamline 下载；ReShade 官方指引 "Do NOT share the
# binaries"，由安装器从 reshade.me 官方下载）。
$githubReleaseDist = Join-Path $dist 'github-release'
# 该目录完全由本脚本生成（$script:distOwnedDirectories），其旧内容已由编译前的
# Remove-DistArtifacts 整目录清除（含 github-release\GenshinFSRBridge_v*）。这里只保证存在。
New-Item -ItemType Directory -Path $githubReleaseDist -Force | Out-Null
$githubArchive = Join-Path $githubReleaseDist "GenshinFSRBridge_v$version.7z"
$githubSourceArchive = Build-FpsPackage -Version $version -ArchiveFormat SevenZip
Copy-Item -LiteralPath $githubSourceArchive -Destination $githubArchive -Force
if (-not $GithubOnly) { Remove-Item -LiteralPath $githubSourceArchive -Force }

Write-Host ''
if ($GithubOnly) {
    Write-Host 'GitHub 发布包构建完成。' -ForegroundColor Green
}
else {
    Write-Host '本地发布包、GitHub 发布包与 FufuLauncher 商城包构建完成。' -ForegroundColor Green
}
foreach ($archive in @($localArchive, $fufuArchive, $githubArchive) | Where-Object { $null -ne $_ }) {
    $item = Get-Item -LiteralPath $archive
    Write-Host "$($item.FullName)  $($item.Length) bytes  SHA256=$((Get-FileHash $archive -Algorithm SHA256).Hash)"
}
