<#
.SYNOPSIS
打包 ELinker 发布产物：ELinker.fne、完整发布压缩包与 SHA256SUMS.txt。
.PARAMETER Version
发布版本号或标签（如 v1.5）；省略时从 src\version.h 读取并加前缀 v。
.PARAMETER FnePath
已编译好的 Release 版 ELinker.fne 路径，默认 build\release\ELinker.fne。
.PARAMETER OutDir
输出目录，默认 dist\release。
.PARAMETER MaxSizeBytes
ELinker.fne 体积上限，默认 4194304（4 MiB）：已发布版本的自动更新不接受更大的文件。
#>
[CmdletBinding()]
param(
    [string]$Version = '',
    [string]$FnePath = '',
    [string]$OutDir = '',
    [int]$MaxSizeBytes = 4194304
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot -Parent
$versionHeader = Get-Content -Raw -Encoding UTF8 (Join-Path $root 'src\version.h')
if ($versionHeader -notmatch 'kVersion\[\]\s*=\s*"([^"]+)"') {
    throw '无法从 src\version.h 读取 kVersion。'
}
$codeVersion = $Matches[1]

if (-not $Version) {
    $Version = "v$codeVersion"
}
$normalized = $Version.TrimStart('v', 'V')
if ($normalized -ne $codeVersion -and -not $normalized.StartsWith("$codeVersion.") -and -not $normalized.StartsWith("$codeVersion-")) {
    throw "发布版本 ($Version) 与 src\version.h 的 kVersion ($codeVersion) 不一致。"
}

$fne = if ($FnePath) { $FnePath } else { Join-Path $root 'build\release\ELinker.fne' }
if (-not (Test-Path -LiteralPath $fne -PathType Leaf)) {
    throw "找不到编译产物：$fne"
}
$fneItem = Get-Item -LiteralPath $fne
if ($fneItem.Length -gt $MaxSizeBytes) {
    throw "ELinker.fne 体积超限：$($fneItem.Length) 字节（上限 $MaxSizeBytes 字节）。"
}

$out = if ($OutDir) { $OutDir } else { Join-Path $root 'dist\release' }
if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Recurse -Force }
[void](New-Item -ItemType Directory -Force -Path $out)

$stage = Join-Path $out "stage-$Version"
[void](New-Item -ItemType Directory -Force -Path $stage)

try {
    Copy-Item -LiteralPath $fne -Destination (Join-Path $stage 'ELinker.fne')
    Copy-Item -LiteralPath $fne -Destination (Join-Path $out 'ELinker.fne')

    $bundleFiles = @(
        'LICENSE',
        'README.md',
        'scripts\install.ps1',
        'docs\ai-install.md',
        'docs\guide.md',
        'docs\mcp-service.md',
        'docs\ai-instructions.md',
        'docs\build.md',
        'docs\dependencies.md',
        'third_party\civetweb\LICENSE.md',
        'third_party\detours\LICENSE.md',
        'third_party\nlohmann\LICENSE.MIT',
        'third_party\e-packager\LICENSE',
        'third_party\e-packager\LICENSE.BlackMoonNG.txt'
    )
    foreach ($rel in $bundleFiles) {
        $src = Join-Path $root $rel
        if (-not (Test-Path -LiteralPath $src -PathType Leaf)) {
            throw "缺少发布必需文件：$rel"
        }
        $dst = Join-Path $stage $rel
        [void](New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst))
        Copy-Item -LiteralPath $src -Destination $dst
    }

    $zipName = "ELinker-$Version-win32.zip"
    $zipPath = Join-Path $out $zipName
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zipPath -CompressionLevel Optimal

    $assets = @('ELinker.fne', $zipName)
    $lines = foreach ($name in $assets) {
        $hash = (Get-FileHash -LiteralPath (Join-Path $out $name) -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $name"
    }
    $utf8NoBom = New-Object Text.UTF8Encoding($false)
    [IO.File]::WriteAllText((Join-Path $out 'SHA256SUMS.txt'), ($lines -join "`n") + "`n", $utf8NoBom)

    Write-Host ("打包完成：{0}（ELinker.fne = {1:N2} KB）" -f $out, ($fneItem.Length / 1KB))
    foreach ($line in $lines) { Write-Host "  $line" }
}
finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
