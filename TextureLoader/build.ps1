# build.ps1 — 构建 TextureLoader.dll
#
# ⚠️ 2026-09-19：原先这里写"自包含，不依赖仓库其他目录"，**是错的**。
# 本模块的 hook 依赖 Detours，而 Detours **只存在于 `Dx11FsrBridge/third_party/detours`**
#（本目录内没有副本）。故构建**必须**在完整仓库检出中进行，或显式传
# `-DDETOURS_ROOT=<...>`（见 CMakeLists 的 TEXTURELOADER_DETOURS_ROOT）。
# CMake 配置阶段会显式校验该依赖并给出可操作的报错。
#
# 用法：powershell -ExecutionPolicy Bypass -File .\build.ps1 [-Configuration Release]
# 前提：已安装 Visual Studio（含 C++ 桌面工作负载）与 CMake；脚本用 vswhere 自动定位 VS。
param(
    [string]$Configuration = "Release"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildDir = Join-Path $root "build"

# ── 控制台代码页闸与构建目录码页认证（2026-12-03，见 docs/OPEN-ISSUES.md 的 §20 条目与 AGENTS.md §三 #28）──────────────────
# CMake + Ninja + MSVC 下 configure 与 build 的控制台代码页必须逐字节一致：
# msvc_deps_prefix 在 CMakeFiles\rules.ninja 里按 configure 时码页写入，cl.exe /showIncludes
# 按 build 时码页输出前缀，Ninja 比较**字节**。两者不配套 ⇒ 所有 #include 依赖记录丢失 ⇒
# 改头文件不重编（AGENTS.md §三 #28）。
# 本判据与 Build-OnlineInstaller.ps1 的对应函数是同一判据（含同一段修复文案与同一编码读法），
# 改动其一必须同步另一处。
# 范围：只约束**经本脚本**发起的 configure/build；手工 cmake -S/-B 不受约束。
# 注意：PowerShell 顺序执行脚本，函数必须先于调用点定义，故三个函数放在这里；
# 调用点分别在 vcvars 导入之后（判据 A）与 configure 成功之后（判据 B）。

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
    # <版本> 目录：CMakeFiles 下唯一匹配 ^\d+(\.\d+)+(-[A-Za-z0-9._-]+)?$ 的目录（兼容 VS 18 内置
    # CMake 的 4.3.1-msvc1 等厂商后缀）；0 个或多个都抛错，不猜。
    $versionDirs = @(Get-ChildItem -LiteralPath $cmakeFiles -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^\d+(\.\d+)+(-[A-Za-z0-9._-]+)?$' })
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

# 用 vswhere 定位 Visual Studio 安装并导入 vcvars64 环境
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere 未找到（需要 Visual Studio 2019/2022+）。"
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "未找到含 C++ 工具的 Visual Studio 安装。"
}
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    throw "vcvars64.bat 未找到：$vcvars"
}
cmd /c "`"$vcvars`" >nul 2>&1 && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "Env:$($matches[1])" -Value $matches[2] }
}

# 判据 A（硬失败闸）：先切码页再回读确认。紧随其后设 OutputEncoding：
# 实测只加 chcp 时本脚本的中文输出（下方 Write-Host 与 throw 文案）会写成 GBK 字节。
$activeCodePage = Set-ConsoleCodePage65001
[Console]::OutputEncoding = [Text.Encoding]::UTF8

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "cmake 不在 PATH（请安装 CMake 或从 VS 开发命令行运行）。"
}

$cmakeArgs = @(
    "-S", $root, "-B", $buildDir, "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=$Configuration"
)
& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

# 判据 B（硬失败闸）：configure 成功之后**无条件**认证（没有「目录已存在才认证」的分支）。
# $LASTEXITCODE 时序：判据 A 里的两个 cmd.exe 会把它刷成 0，故必须排在 cmake 之前，
# 且下面两条 cmake 与各自的 $LASTEXITCODE 检查之间不得插入任何原生命令。
Assert-BuildDirCodePageConsistent -BuildDir $buildDir -ActiveCodePage $activeCodePage

& cmake --build $buildDir --config $Configuration
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }

$dll = Join-Path $buildDir "TextureLoader.dll"
# 2026-09-19：显式校验产物存在。此前只打印路径不检查，
# 产物缺失时脚本仍"成功"退出（调用方以为可以部署，实际 deploy 才报错）。
if (-not (Test-Path -LiteralPath $dll)) {
    throw "构建报告成功但未找到产物: $dll"
}
$item = Get-Item -LiteralPath $dll
Write-Host ("OK -> {0}  {1} B  sha={2}" -f $dll, $item.Length,
    (Get-FileHash $dll -Algorithm SHA256).Hash.Substring(0, 8))
Write-Host '下一步：.\deploy-test.ps1（部署到宿主插件路线；产物即此 TextureLoader.dll）'
