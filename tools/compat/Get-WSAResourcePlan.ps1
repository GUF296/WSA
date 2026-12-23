# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Runtime,
    [int] $CpuCount,
    [int] $MemoryMiB,
    [int] $SettingsMemoryMiB,
    [int] $TotalMiB,
    [int] $AvailableMiB,
    [int] $LogicalProcessors,
    [switch] $DisplayDma,
    [switch] $PlanOnly
)

$ErrorActionPreference = 'Stop'
if (!$TotalMiB) {
    $os = Get-CimInstance -ClassName Win32_OperatingSystem
    $TotalMiB = [int][Math]::Floor($os.TotalVisibleMemorySize / 1024)
    $AvailableMiB = [int][Math]::Floor([Math]::Min([long]$os.FreePhysicalMemory, [long]$os.FreeVirtualMemory) / 1024)
}
if (!$LogicalProcessors) { $LogicalProcessors = [Environment]::ProcessorCount }
$maxCpus = [Math]::Min(8, $LogicalProcessors)
$stored = Join-Path $PSScriptRoot 'WSA.processors'
if (!$CpuCount -and (Test-Path -LiteralPath $stored -PathType Leaf)) {
    $saved = (Get-Content -LiteralPath $stored -Raw).Trim()
    if ($saved -notmatch '^[1-8]$') { throw 'Invalid WSA.processors value.' }
    $CpuCount = [int]$saved
}
if (!$CpuCount) { $CpuCount = [Math]::Min(2, $maxCpus) }
if ($CpuCount -lt 1 -or $CpuCount -gt $maxCpus) { throw "Select 1 to $maxCpus virtual processors." }
$roundedGiB = [int][Math]::Ceiling($TotalMiB / 1024)
$requested = if ($MemoryMiB) { $MemoryMiB } elseif ($SettingsMemoryMiB) { $SettingsMemoryMiB }
    elseif ($roundedGiB -ge 12) { 6144 } elseif ($roundedGiB -ge 8) { 4096 }
    elseif ($roundedGiB -gt 4) { 3072 } else { 2048 }
if ($requested -lt 2048) { throw 'Graphical Android requires at least 2048 MiB.' }

# All LEND pages are resident for the life of the VM. Leave room for
# Windows, the DMA pool, the separate GPU BAR and the Vulkan host process.
$reserve = if ($TotalMiB -lt 8192) { 1536 } else { 2560 }
if ($DisplayDma) { $reserve += 256 }
$budget = $AvailableMiB - $reserve
$name = "Android-${CpuCount}C-$requested"
$packet = if ($DisplayDma) {
    Join-Path (Join-Path $Runtime 'Profiles-Display') "$name.json"
} elseif ($CpuCount -eq 2 -and $requested -eq 2048) {
    Join-Path $Runtime "$name.pgv"
} else {
    Join-Path (Join-Path $Runtime 'Profiles') "$name.json"
}
if (!(Test-Path -LiteralPath $packet -PathType Leaf)) {
    throw "没有适用于 $CpuCount 个虚拟处理器、$requested MiB 内存的启动包。内存设置未更改。"
}
if (!$PlanOnly -and $requested -gt $budget) {
    throw "Android 需要 $requested MiB 内存。Windows 当前可用 $AvailableMiB MiB，启动时还需为系统和图形保留 $reserve MiB。请释放内存后重试，或在高级设置中选择较小的值。内存设置未更改。"
}
[pscustomobject]@{
    CpuCount = $CpuCount
    RequestedMemoryMiB = $requested
    InitialMemoryMiB = $requested
    AvailableMiB = $AvailableMiB
    HostReserveMiB = $reserve
    DmaPoolMiB = $(if ($DisplayDma) { 384 } else { 128 })
    GpuBarMiB = 64
    CanAllocateNow = ($requested -le $budget)
    BootPackets = @($packet)
    AttemptsMiB = @($requested)
}
