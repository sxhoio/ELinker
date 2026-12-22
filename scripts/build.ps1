<#
.SYNOPSIS
配置、编译并测试 ELinker。
.PARAMETER Config
Debug（默认）或 Release。
.PARAMETER Clean
先删除该配置的构建目录。
.PARAMETER NoTest
只编译，不跑单元测试。平时改代码用它，交付前再完整跑一次。
.PARAMETER SdkDir
易语言支持库 SDK 中 lib2.h 所在的目录。省略时沿用上次的设置或默认值。
#>
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Config = 'Debug',
    [switch]$Clean,
    [switch]$NoTest,
    [string]$SdkDir
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$preset = $Config.ToLower()

function Invoke-Step([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program $Arguments 失败，退出码 $LASTEXITCODE" }
}

# 载入 v145 工具集的 x86 编译环境。
function Import-VcEnvironment {
    $installer = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer'
    $vs = & "$installer\vswhere.exe" -latest -version '[18,19)' -property installationPath
    if (-not $vs) { throw '找不到 Visual Studio 2026。' }

    $build = Join-Path $vs 'VC\Auxiliary\Build'
    $toolset = (Get-Content "$build\Microsoft.VCToolsVersion.v145.default.txt" -TotalCount 1).Trim()
    $env:PATH = "$installer;$env:PATH"  # vcvars32.bat 自己也要调用 vswhere
    $lines = cmd /d /c "`"$build\vcvars32.bat`" -vcvars_ver=$toolset && set"
    if ($LASTEXITCODE -ne 0) { throw "载入编译环境失败：$lines" }
    foreach ($line in $lines) {
        if ($line -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
    }

    # CMake 用 VS 自带的 Ninja。
    $env:PATH = "$vs\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;$env:PATH"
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

    $configure = @('--preset', $preset)
    if ($SdkDir) { $configure += "-DELINKER_SDK_DIR=$SdkDir" }
    Invoke-Step cmake $configure
    Invoke-Step cmake @('--build', '--preset', $preset, '--parallel', '16')
    if (-not $NoTest) { Invoke-Step ctest @('--preset', $preset, '-j', '8') }
    Write-Host "完成：$root\build\$preset\ELinker.fne"
}
finally {
    Pop-Location
    $self.PriorityClass = $savedPriority
    # 还原环境变量，避免影响调用者的会话。
    Get-ChildItem env: | Where-Object Name -NotIn $savedEnv.Name | Remove-Item
    $savedEnv | ForEach-Object { Set-Item "env:$($_.Name)" $_.Value }
}
