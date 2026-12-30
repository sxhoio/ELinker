<#
把 ELinker.fne 装进易语言并勾选启用；-Uninstall 移除；-DryRun 只显示会做什么。
启用列表是 HKCU\Software\FlySky\E\EInf40\SaveStr40 里几组字符串中的第 5 组：5.95 有 7 组，5.93 的补丁版有 6 组。
#>
[CmdletBinding()]
param(
    [string]$IdeDir = '',
    [string]$File,
    [switch]$Uninstall,
    [switch]$DryRun,
    # 下面几个只给测试用：HKCU 下代替 Software\FlySky 的键、备份目录、在哪一步之后故意失败、ELinker 的数据目录、
    # 装成哪个版本的 Windows、到哪个目录找系统的 32 位 DLL
    [string]$RegistryRoot = 'Software\FlySky',
    [string]$BackupRoot = (Join-Path $env:LOCALAPPDATA 'ELinker\install-backup'),
    [ValidateSet('', 'Copy', 'Registry')][string]$FailAfter = '',
    [string]$DataDir = (Join-Path $env:LOCALAPPDATA 'ELinker'),
    [string]$WindowsVersion = '',
    [string]$SystemDir = ''
)

# 要能在 Windows 7 自带的 PowerShell 2.0 里运行，不要用更新的命令和写法。

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

$LibraryName = 'ELinker'
$LibraryGroup = 4                                   # 启用的支持库名称在这一组
$GroupCounts = 6, 7
$TestLock = $env:ELINKER_TEST_LOCK
$ProjectDir = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$Windows = if ($WindowsVersion) { [Version]$WindowsVersion } else { [Environment]::OSVersion.Version }
$Latin1 = [Text.Encoding]::GetEncoding(28591)       # 名称按原始字节处理，这里只用来比较 ASCII

function Get-Sha256([string]$Path) {
    $stream = [IO.File]::OpenRead((Get-FullPath $Path))
    try { [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Close() }
}

function Get-FullPath([string]$Path) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
}

# 这台电脑的系统能不能加载 ELinker.fne。返回要告诉用户的话，能加载时返回空。Windows 10 起什么都不缺，不查
function Get-SystemProblem {
    if ($Windows.Major -ge 10) { return '' }
    if ($Windows -lt [Version]'6.1.7601') { return '这台电脑的 Windows 太旧，ELinker 需要 Windows 7 SP1 或更新的系统。' }
    $folder = $SystemDir
    if (-not $folder) {
        $folder = Join-Path $env:SystemRoot 'SysWOW64'   # 易语言是 32 位程序。64 位系统的 32 位 DLL 在这里
        if (-not (Test-Path -LiteralPath $folder -PathType Container)) { $folder = Join-Path $env:SystemRoot 'System32' }
    }
    $names = @('ucrtbase.dll') + @('convert', 'heap', 'locale', 'math', 'runtime', 'stdio', 'string', 'time', 'utility' |
        ForEach-Object { "api-ms-win-crt-$_-l1-1-0.dll" })
    $missing = @($names | Where-Object { -not (Test-Path -LiteralPath (Join-Path $folder $_) -PathType Leaf) })
    if (-not $missing.Count) { return '' }
    '这台电脑没有微软的通用 C 运行库（Universal C Runtime），装上 ELinker 也加载不了。' +
    '请先装微软的更新 KB2999226：在 Windows Update 里找，或者到 https://support.microsoft.com/help/2999226 下载，' +
    "32 位系统选 x86，64 位系统选 x64。装好并重启后再运行本脚本。（缺少 $($missing[0]) 等 $($missing.Count) 个文件）"
}

# 返回正在运行的 e.exe：This 是本目录的（读不到路径的也算，宁可多拦），Other 是别处的
function Get-RunningIde([string]$Directory) {
    $target = [IO.Path]::GetFullPath((Join-Path $Directory 'e.exe'))
    $here = @(); $other = @()
    $query = "Name='e.exe'"
    $processes = @(
        if (Get-Command Get-CimInstance -ErrorAction SilentlyContinue) { Get-CimInstance Win32_Process -Filter $query }
        else { Get-WmiObject Win32_Process -Filter $query }
    )
    foreach ($process in $processes) {
        $path = $process.ExecutablePath
        if (-not $path -or [IO.Path]::GetFullPath($path) -ieq $target) { $here += $process.ProcessId }
        else { $other += $path }
    }
    @{ This = $here; Other = $other }
}

function Invoke-Crypt([byte[]]$Data, [int]$Size) {
    $key = [BitConverter]::GetBytes([int]($Size -bxor 0x012D12AB))
    $result = New-Object byte[] $Data.Length
    for ($i = 0; $i -lt $Data.Length; $i++) { $result[$i] = $Data[$i] -bxor $key[($i + 1) -band 3] }
    , $result
}

function ConvertFrom-LibraryValue([byte[]]$Raw) {
    $bad = '支持库启用列表的格式和预期不同，没有改动它。'
    if ($Raw.Length -lt 12 -or [BitConverter]::ToInt32($Raw, 4) -ne $Raw.Length) { throw $bad }
    $groupCount = [BitConverter]::ToInt32($Raw, 8)
    if ($GroupCounts -notcontains $groupCount) { throw $bad }
    $body = New-Object byte[] ($Raw.Length - 12)
    [Array]::Copy($Raw, 12, $body, 0, $body.Length)
    $data = Invoke-Crypt $body $Raw.Length
    $pos = 0
    $groups = New-Object 'System.Collections.Generic.List[object]'
    for ($g = 0; $g -lt $groupCount; $g++) {
        if ($pos + 4 -gt $data.Length) { throw $bad }
        $count = [BitConverter]::ToInt32($data, $pos); $pos += 4
        $group = New-Object System.Collections.ArrayList
        for ($i = 0; $i -lt $count; $i++) {
            if ($pos + 4 -gt $data.Length) { throw $bad }
            $length = [BitConverter]::ToInt32($data, $pos); $pos += 4
            if ($length -lt 0 -or $length -gt $data.Length - $pos) { throw $bad }
            $item = New-Object byte[] $length
            [Array]::Copy($data, $pos, $item, 0, $length); $pos += $length
            [void]$group.Add($item)
        }
        $groups.Add($group)
    }
    if ($pos -ne $data.Length) { throw $bad }
    for ($g = 0; $g -lt $groupCount; $g++) {
        if ($g -ne $LibraryGroup -and @($groups[$g] | Where-Object { $Latin1.GetString($_) -ieq 'spec' }).Count) { throw $bad }
    }
    @{ Version = [BitConverter]::ToInt32($Raw, 0); Groups = $groups }
}

function ConvertTo-LibraryValue($List) {
    $stream = New-Object IO.MemoryStream
    $writer = New-Object IO.BinaryWriter $stream
    foreach ($group in $List.Groups) {
        $writer.Write([int]$group.Count)
        foreach ($item in $group) { $writer.Write([int]$item.Length); $writer.Write([byte[]]$item) }
    }
    $body = $stream.ToArray()
    $size = $body.Length + 12
    $result = New-Object byte[] $size
    [Array]::Copy([BitConverter]::GetBytes([int]$List.Version), 0, $result, 0, 4)
    [Array]::Copy([BitConverter]::GetBytes([int]$size), 0, $result, 4, 4)
    [Array]::Copy([BitConverter]::GetBytes([int]$List.Groups.Count), 0, $result, 8, 4)
    [Array]::Copy((Invoke-Crypt $body $size), 0, $result, 12, $body.Length)
    , $result
}

# 不存在时返回 $null
function Read-LibraryValue([string]$Root) {
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("$Root\E\EInf40")
    if (-not $key) { return $null }
    try {
        $value = $key.GetValue('SaveStr40')
        if ($null -eq $value) { return $null }
        if ($key.GetValueKind('SaveStr40') -ne 'Binary') { throw 'SaveStr40 不是二进制值，没有改动它。' }
        , ([byte[]]$value)
    } finally { $key.Close() }
}

function Write-LibraryValue([string]$Root, [byte[]]$Value) {
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("$Root\E\EInf40", $true)
    if (-not $key) { throw '找不到易语言的设置键。' }
    try { $key.SetValue('SaveStr40', $Value, [Microsoft.Win32.RegistryValueKind]::Binary) } finally { $key.Close() }
}

function Test-Enabled($List) {
    @($List.Groups[$LibraryGroup] | Where-Object { $Latin1.GetString($_) -ieq $LibraryName }).Count -gt 0
}

# 返回改好的新值；本来就是想要的状态时返回 $null。其他支持库和顺序不变
function Get-ChangedValue([byte[]]$Raw, [bool]$Enable) {
    $list = ConvertFrom-LibraryValue $Raw
    if ((Test-Enabled $list) -eq $Enable) { return $null }
    $group = $list.Groups[$LibraryGroup]
    if ($Enable) { [void]$group.Add($Latin1.GetBytes($LibraryName)) }
    else {
        for ($i = $group.Count - 1; $i -ge 0; $i--) {
            if ($Latin1.GetString($group[$i]) -ieq $LibraryName) { $group.RemoveAt($i) }
        }
    }
    , (ConvertTo-LibraryValue $list)
}

function Test-SameBytes($A, $B) {
    $null -ne $A -and $null -ne $B -and [Convert]::ToBase64String($A) -ceq [Convert]::ToBase64String($B)
}

function New-Backup([string]$Target, [bool]$HasRegistry) {
    $folder = Join-Path (Get-FullPath $BackupRoot) (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
    [void](New-Item -ItemType Directory -Force -Path $folder)
    if ($HasRegistry) {
        & reg.exe export "HKCU\$RegistryRoot" (Join-Path $folder 'FlySky.reg') /y | Out-Null
        if ($LASTEXITCODE -ne 0) { throw '备份注册表失败。' }
    }
    if (Test-Path -LiteralPath $Target -PathType Leaf) {
        $copy = Join-Path $folder 'ELinker.fne'
        Copy-Item -LiteralPath $Target -Destination $copy
        if ((Get-Sha256 $copy) -ne (Get-Sha256 $Target)) { throw '备份 ELinker.fne 后哈希不一致。' }
    }
    $folder
}

# 只撤销本次改过的两样东西
function Restore-Before([string]$Folder, [string]$Target, [bool]$HadFile, $OldValue) {
    $ok = $true
    try {
        if ($null -ne $OldValue -and -not (Test-SameBytes (Read-LibraryValue $RegistryRoot) $OldValue)) {
            Write-LibraryValue $RegistryRoot $OldValue
        }
    } catch { $ok = $false; Write-Host "还原启用列表失败：$($_.Exception.Message)" }
    try {
        if ($HadFile) {
            $copy = Join-Path $Folder 'ELinker.fne'
            if (-not (Test-Path -LiteralPath $Target) -or (Get-Sha256 $Target) -ne (Get-Sha256 $copy)) {
                Copy-Item -LiteralPath $copy -Destination $Target -Force
            }
        } elseif (Test-Path -LiteralPath $Target -PathType Leaf) {
            Remove-Item -LiteralPath $Target -Force
        }
    } catch { $ok = $false; Write-Host "还原 ELinker.fne 失败：$($_.Exception.Message)" }
    if ($ok) { Write-Host '已还原到操作前的状态。' }
    else { Write-Host "没能完全还原，备份在 $Folder" }
}

# 1.5.3 及以前的版本可能装过 e-packager、缓存过解包结果。只删那时放下的文件
function Remove-OldPackager([string]$Folder) {
    $tools = Join-Path $Folder 'tools'
    $external = Join-Path $Folder 'external'
    foreach ($name in 'e-packager.exe', 'e-packager.log', 'e-packager-LICENSE', 'e-packager-LICENSE.BlackMoonNG.txt') {
        $path = Join-Path $tools $name
        if (Test-Path -LiteralPath $path -PathType Leaf) { Remove-Item -LiteralPath $path -Force }
    }
    if (Test-Path -LiteralPath $external -PathType Container) {
        Get-ChildItem -LiteralPath $external -Force | Where-Object {
            $_.PSIsContainer -and ('.tmp', '.tmp-get' -contains $_.Name -or (Test-Path -LiteralPath (Join-Path $_.FullName '.elinker.json')))
        } | ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force }
    }
    foreach ($path in $tools, $external) {
        if ((Test-Path -LiteralPath $path -PathType Container) -and -not (Get-ChildItem -LiteralPath $path -Force)) {
            Remove-Item -LiteralPath $path -Force
        }
    }
}

function Invoke-Main {
    $action = if ($Uninstall) { '卸载' } else { '安装' }
    $ide = Get-FullPath $IdeDir
    $exe = Join-Path $ide 'e.exe'
    $lib = Join-Path $ide 'lib'
    $target = Join-Path $lib 'ELinker.fne'
    if (-not (Test-Path -LiteralPath $lib -PathType Container)) { throw "找不到支持库目录：$lib" }

    $source = $null
    if (-not $Uninstall) {
        if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "找不到 $exe" }
        # 不看 e.exe 的哈希：能不能用由 ELinker 在易语言里核对
        if (-not (Test-Path -LiteralPath (Join-Path $lib 'krnln.fne') -PathType Leaf)) { throw "$ide 不是易语言目录：lib 里没有核心支持库 krnln.fne。" }
        $source = if ($File) { Get-FullPath $File } else { Join-Path $ProjectDir 'build\release\ELinker.fne' }
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "找不到要安装的文件：$source" }
        if ($source -ieq $target) { throw '要安装的文件就是已安装的那个，请用 -File 指定编译出的文件。' }
    }

    $blockers = @()
    if (-not $Uninstall) {
        $problem = Get-SystemProblem
        if ($problem) { $blockers += $problem }
    }
    $running = Get-RunningIde $ide
    if (@($running.This).Count) { $blockers += "易语言正在运行（进程 $($running.This -join '、')）。请保存工程并关闭它，再运行本脚本。" }
    if ($TestLock -and $RegistryRoot -ieq 'Software\FlySky' -and (Test-Path -LiteralPath $TestLock)) {
        $blockers += "有自动测试在使用易语言（$TestLock），它结束时会还原注册表。请等测试结束再运行。"
    }
    foreach ($path in $running.Other) {
        Write-Host "注意：另一个易语言正在运行（$path）。两者共用设置，它退出时可能覆盖本次改动，建议先关闭。"
    }

    $old = Read-LibraryValue $RegistryRoot
    $new = $null
    if ($null -ne $old) { $new = Get-ChangedValue $old (-not $Uninstall) }
    elseif (-not $Uninstall) { throw '找不到易语言的支持库设置。请先打开一次易语言并正常关闭。' }
    $hadFile = Test-Path -LiteralPath $target -PathType Leaf

    if ($DryRun) {
        Write-Host "【演练】$action，不做任何改动。"
        foreach ($text in $blockers) { Write-Host "现在不能执行：$text" }
        Write-Host "备份到：$(Get-FullPath $BackupRoot)\<时间>\（注册表 HKCU\$RegistryRoot$(if ($hadFile) { '、现有的 ELinker.fne' })）"
        if ($Uninstall) {
            Write-Host $(if ($hadFile) { "删除：$target" } else { "文件不存在，不用删：$target" })
            Write-Host $(if ($null -ne $new) { '启用列表：去掉 ELinker' } else { '启用列表：本来就没有 ELinker' })
        } else {
            $same = $hadFile -and (Get-Sha256 $source) -eq (Get-Sha256 $target)
            Write-Host "复制：$source -> $target$(if ($same) { '（内容相同）' } elseif ($hadFile) { '（覆盖旧版）' })"
            Write-Host $(if ($null -ne $new) { '启用列表：末尾加上 ELinker' } else { '启用列表：已有 ELinker，不改' })
        }
        return
    }

    if ($blockers.Count) { throw ($blockers -join [Environment]::NewLine) }
    if ($Uninstall -and -not $hadFile -and $null -eq $new) {
        Remove-OldPackager (Get-FullPath $DataDir)
        Write-Host '没有装 ELinker，不用卸载。'
        return
    }

    $folder = New-Backup $target ($null -ne $old)
    Write-Host "已备份到 $folder"
    $done = $false
    try {
        if ($Uninstall) {
            if ($null -ne $new) { Write-LibraryValue $RegistryRoot $new }
            if ($FailAfter -eq 'Registry') { throw '测试用的故意失败' }
            if ($hadFile) { Remove-Item -LiteralPath $target -Force }
            if ($FailAfter -eq 'Copy') { throw '测试用的故意失败' }
        } else {
            $hash = Get-Sha256 $source
            Copy-Item -LiteralPath $source -Destination $target -Force
            if ((Get-Sha256 $target) -ne $hash) { throw '复制后哈希不一致。' }
            if ($FailAfter -eq 'Copy') { throw '测试用的故意失败' }
            if ($null -ne $new) { Write-LibraryValue $RegistryRoot $new }
            if ($FailAfter -eq 'Registry') { throw '测试用的故意失败' }
        }

        # 再读一遍确认
        $now = Read-LibraryValue $RegistryRoot
        $expected = if ($null -ne $new) { $new } else { $old }
        if ($null -ne $expected) {
            if (-not (Test-SameBytes $now $expected) -or (Test-Enabled (ConvertFrom-LibraryValue $now)) -eq [bool]$Uninstall) {
                throw '启用列表读回来和预期不一致。'
            }
        }
        if ((Test-Path -LiteralPath $target) -eq [bool]$Uninstall) { throw 'ELinker.fne 的状态和预期不一致。' }
        $done = $true
    } finally {
        if (-not $done) {
            Restore-Before $folder $target $hadFile $old
        }
    }

    if ($Uninstall) {
        try { Remove-OldPackager (Get-FullPath $DataDir) }
        catch { Write-Host "注意：以前版本留下的 e-packager 没删干净（$($_.Exception.Message)）" }
    }

    if ($Uninstall) { Write-Host '卸载完成。' }
    else { Write-Host "安装完成：$target，已勾选启用。打开易语言即可使用。" }
}

try { Invoke-Main }
catch {
    Write-Host "失败：$($_.Exception.Message)"
    exit 1
}
exit 0
