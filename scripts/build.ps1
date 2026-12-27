<#
.SYNOPSIS
配置、编译并测试 ELinker。
.PARAMETER Config
Debug（默认）、Release 或 Dev。Dev 和 Release 一样，只是不开全程序优化，改一行几秒编完；发布和量体积用 Release。
.PARAMETER Clean
先删除该配置的构建目录。
.PARAMETER NoTest
只编译 ELinker.fne，不编也不跑单元测试。平时改代码用它，交付前再完整跑一次。
.PARAMETER Target
和 -NoTest 一起用：改为编译这些目标，例如 ELinker,core_test。
.PARAMETER SdkDir
易语言支持库 SDK 中 lib2.h 所在的目录。省略时沿用上次的设置或默认值。
.PARAMETER Toolset
指定 MSVC 工具集版本，例如 14.44。省略时用已安装的 Visual Studio 的默认版本。
#>
param(
    [ValidateSet('Debug', 'Release', 'Dev')]
    [string]$Config = 'Debug',
    [switch]$Clean,
    [switch]$NoTest,
    [string]$SdkDir,
    [string]$Toolset,
    [string[]]$Target = @('ELinker')
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$preset = $Config.ToLower()

function Invoke-Step([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program $Arguments 失败，退出码 $LASTEXITCODE" }
}

# vcvars32.bat 要跑几秒，把它改动的环境变量存下来。安装位置、工具集版本、Windows SDK 有变化就重新取。
function Invoke-Vcvars([string]$Vs, [string]$Script, [string]$ToolsetArg) {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include'
    $compilers = Join-Path $Vs 'VC\Tools\MSVC'
    $key = @(
        $Vs, $ToolsetArg, (Get-Item -LiteralPath $Script).LastWriteTimeUtc.Ticks,
        (Get-ChildItem -LiteralPath $compilers -Name -ErrorAction SilentlyContinue),
        (Get-ChildItem -LiteralPath $kits -Name -ErrorAction SilentlyContinue),
        $env:INCLUDE, $env:LIB, $env:LIBPATH
    ) -join '|'
    $cache = Join-Path $root "build\vcvars$($ToolsetArg -replace '[^0-9.]', '').json"
    $saved = $null
    # 已经在 VS 的命令行里时，vcvars 改动的只是一部分，既不能存也不能用存下的。
    $reusable = -not $env:VSCMD_VER
    if ($reusable -and (Test-Path -LiteralPath $cache)) {
        try { $saved = Get-Content -LiteralPath $cache -Raw -Encoding utf8 | ConvertFrom-Json } catch { }
    }
    if ($saved -and $saved.key -ceq $key) {
        foreach ($item in $saved.variables.PSObject.Properties) { Set-Item "env:$($item.Name)" $item.Value }
        $env:PATH = "$($saved.path);$env:PATH"
        return
    }

    $before = @{}
    Get-ChildItem env: | ForEach-Object { $before[$_.Name] = $_.Value }
    $lines = cmd /d /c "`"$Script`"$ToolsetArg && set"
    if ($LASTEXITCODE -ne 0) { throw "载入编译环境失败：$lines" }
    foreach ($line in $lines) {
        if ($line -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
    }
    if (-not $reusable -or -not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { return }

    $variables = @{}
    Get-ChildItem env: | Where-Object { $_.Name -ne 'PATH' -and $before[$_.Name] -cne $_.Value } |
        ForEach-Object { $variables[$_.Name] = $_.Value }
    $old = $before['PATH'] -split ';'
    $added = ($env:PATH -split ';' | Where-Object { $_ -and $_ -notin $old }) -join ';'
    [void](New-Item -ItemType Directory -Force (Split-Path $cache))
    @{ key = $key; variables = $variables; path = $added } | ConvertTo-Json | Set-Content -LiteralPath $cache -Encoding utf8
}

# 载入 MSVC（优先 VS 2026 v145，兼容 VS 2022 v143）的 x86 编译环境。
function Import-VcEnvironment {
    $installer = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer'
    $vswhere = Join-Path $installer 'vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { throw '找不到 vswhere.exe，请安装 Visual Studio 2022 或 2026。' }

    $vs = $null
    $toolsetFile = $null
    foreach ($candidate in @(
        @{ Range = '[18,19)'; File = 'Microsoft.VCToolsVersion.v145.default.txt' },
        @{ Range = '[17,18)'; File = 'Microsoft.VCToolsVersion.v143.default.txt' }
    )) {
        $found = & $vswhere -latest -products * -version $candidate.Range -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($found) {
            $vs = $found
            $toolsetFile = $candidate.File
            break
        }
    }
    if (-not $vs) { throw '找不到含 C++ x86 工具集的 Visual Studio 2022 或 2026。' }

    $build = Join-Path $vs 'VC\Auxiliary\Build'
    $versionPath = Join-Path $build $toolsetFile
    if (-not (Test-Path -LiteralPath $versionPath)) {
        $versionPath = Join-Path $build 'Microsoft.VCToolsVersion.default.txt'
    }
    $toolsetArg = ''
    if ($Toolset) {
        $toolsetArg = " -vcvars_ver=$Toolset"
    } elseif (Test-Path -LiteralPath $versionPath) {
        $default = (Get-Content $versionPath -TotalCount 1).Trim()
        if ($default) { $toolsetArg = " -vcvars_ver=$default" }
    }

    $env:PATH = "$installer;$env:PATH"  # vcvars32.bat 自己也要调用 vswhere
    Invoke-Vcvars $vs "$build\vcvars32.bat" $toolsetArg

    # 优先用 VS 自带的 Ninja；没有则沿用 PATH 里的 Ninja。
    $ninjaDir = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    if (Test-Path -LiteralPath (Join-Path $ninjaDir 'ninja.exe')) {
        $env:PATH = "$ninjaDir;$env:PATH"
    }
}

$savedEnv = Get-ChildItem env:
$self = Get-Process -Id $PID
$savedPriority = $self.PriorityClass
Push-Location $root
try {
    # 编译和测试不和用户抢 CPU。子进程会继承这个优先级。
    $self.PriorityClass = 'BelowNormal'
    Import-VcEnvironment

    if ($Clean -and (Test-Path "build\$preset")) { Remove-Item "build\$preset" -Recurse -Force }

    # 配置过、工具集和预设都没变就不再配置。CMakeLists.txt 改了，编译时 Ninja 会自己重新配置。
    $stamp = "build\$preset\configured.txt"
    $configured = "$env:VCToolsInstallDir|$env:WindowsSDKVersion|$((Get-FileHash -LiteralPath CMakePresets.json).Hash)"
    if ($SdkDir -or -not (Test-Path "build\$preset\build.ninja") -or -not (Test-Path $stamp) -or
        (Get-Content $stamp -TotalCount 1) -cne $configured) {
        if (Test-Path $stamp) { Remove-Item $stamp }
        $configure = @('--preset', $preset)
        $sdk = $SdkDir
        # 换了工具集要从头配置：直接重新配置会留下旧的 C 编译器，链接时失败。SDK 路径从旧缓存带过来。
        $cache = "build\$preset\CMakeCache.txt"
        if (Test-Path $cache) {
            $compilers = Select-String -LiteralPath $cache -Pattern '^CMAKE_(C|CXX)_COMPILER:\w+=(.+/cl\.exe)$' |
                ForEach-Object { $_.Matches[0].Groups[2].Value }
            $tools = $env:VCToolsInstallDir.Replace('\', '/')
            if ($compilers | Where-Object { -not $_.StartsWith($tools, [StringComparison]::OrdinalIgnoreCase) }) {
                $configure += '--fresh'
                $line = Select-String -LiteralPath $cache -Pattern '^ELINKER_SDK_DIR:\w+=(.+)$'
                if (-not $sdk -and $line) { $sdk = $line.Matches[0].Groups[1].Value }
            }
        }
        if ($sdk) { $configure += "-DELINKER_SDK_DIR=$sdk" }
        Invoke-Step cmake $configure
        Set-Content $stamp $configured
    }
    $buildArgs = @('--build', '--preset', $preset, '--parallel', '16')
    if ($NoTest) { $buildArgs += @('--target') + ($Target -split ',') }
    Invoke-Step cmake $buildArgs
    if (-not $NoTest) {
        # 有的测试会检查耗时和端口，核少的机器（如 GitHub）上同时跑会互相拖慢而误报。
        $jobs = [Math]::Max(1, [Math]::Min(8, [int][Math]::Floor([Environment]::ProcessorCount / 4)))
        Invoke-Step ctest @('--preset', $preset, '-j', "$jobs")
    }
    Write-Host "完成：$root\build\$preset\ELinker.fne"
}
finally {
    Pop-Location
    $self.PriorityClass = $savedPriority
    # 还原环境变量，避免影响调用者的会话。
    Get-ChildItem env: | Where-Object Name -NotIn $savedEnv.Name | Remove-Item
    $savedEnv | ForEach-Object { Set-Item "env:$($_.Name)" $_.Value }
}
