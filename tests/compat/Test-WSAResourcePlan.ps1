# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline only. No driver requests or virtual disk access.
[CmdletBinding()]
param([Parameter(Mandatory)][string] $Runtime, [switch] $DisplayDma)

$ErrorActionPreference = 'Stop'
$planner = Join-Path $PSScriptRoot 'Get-WSAResourcePlan.ps1'
$reader = Join-Path $PSScriptRoot 'Read-WSABootPacket.ps1'
$tested = 0
foreach ($count in 1..8) {
    foreach ($mib in 2048,2304,2560,3072,4096,6144,8192,12288,16384) {
        $plan = & $planner -Runtime $Runtime -DisplayDma:$DisplayDma -MemoryMiB $mib -CpuCount $count -LogicalProcessors 8 -TotalMiB 24576 -AvailableMiB 20480
        if ($plan.CpuCount -ne $count -or !$plan.CanAllocateNow -or $plan.InitialMemoryMiB -ne $mib -or
            $plan.RequestedMemoryMiB -ne $mib -or $plan.BootPackets.Count -ne 1 -or
            $plan.AttemptsMiB.Count -ne 1 -or $plan.AttemptsMiB[0] -ne $mib) {
            throw "Unexpected allocation for $count CPUs and $mib MiB."
        }
        $file = $plan.BootPackets[0]
        if ($file.EndsWith('.json')) { $blob = & $reader -Path $file }
        else { $blob = [IO.File]::ReadAllBytes($file) }
        $flags = [BitConverter]::ToUInt32($blob,40)
        $expectedPool = if ($DisplayDma) { 384 } else { 128 }
        if ([bool]($flags -band 32768) -ne [bool]$DisplayDma -or $plan.DmaPoolMiB -ne $expectedPool -or
            $plan.GpuBarMiB -ne 64 -or $plan.HostReserveMiB -ne (2560 + $expectedPool - 128)) {
            throw "Incorrect display DMA profile for $file."
        }
        $dt = [BitConverter]::ToUInt32($blob,96)
        $offset = [BitConverter]::ToUInt32($blob,100)
        $length = [BitConverter]::ToUInt32($blob,104)
        $bootLength = [BitConverter]::ToUInt32($blob,$dt-20)
        $boot = [Text.Encoding]::ASCII.GetString($blob,$dt-20-$bootLength,$bootLength)
        $dts = [Text.Encoding]::ASCII.GetString($blob,$dt,8192)
        if ($blob.Length -ne $dt + $length -or $offset + [long]$length -ne [Math]::Min(4GB, [long]$mib * 1MB) -or
            $boot -notmatch ('androidboot.ddr_size = "{0}MB"' -f $mib) -or $dts -notmatch "maxcpus=$count " -or
            [regex]::Matches($dts,'cpu@[0-7]\x00').Count -ne $count -or
            [BitConverter]::ToUInt32($blob,$dt) -ne 0xedfe0dd0L) {
            throw "Incorrect RAM, bootconfig or DTB for $file."
        }
        ++$tested
        $blob = $null
    }
}
# A plan is informational, even if there is currently too little RAM to start.
$minimum = if ($DisplayDma) { 19200 } else { 18944 }
foreach ($available in 3171,13500,($minimum-1),$minimum,20480) {
    $argsPlan = @{ Runtime=$Runtime; DisplayDma=$DisplayDma; SettingsMemoryMiB=16384; CpuCount=2; LogicalProcessors=8
                   TotalMiB=24576; AvailableMiB=$available }
    $plan = & $planner @argsPlan -PlanOnly
    if ($plan.RequestedMemoryMiB -ne 16384 -or $plan.InitialMemoryMiB -ne 16384 -or
        $plan.CanAllocateNow -ne ($available -ge (16384 + $plan.HostReserveMiB)) -or $plan.BootPackets.Count -ne 1 -or
        $plan.BootPackets[0] -notlike '*Android-2C-16384.json' -or ($plan.AttemptsMiB -join ',') -ne '16384') {
        throw "Changed the 16 GiB selection with $available MiB free."
    }
    $failed = $false
    try { $actual = & $planner @argsPlan }
    catch {
        if ($_.Exception.Message -notlike '*16384*') { throw }
        $failed = $true
    }
    if ($failed -eq $plan.CanAllocateNow -or (!$failed -and $actual.InitialMemoryMiB -ne 16384)) {
        throw "Incorrect launch decision with $available MiB free."
    }
}
foreach ($case in @(@(4096,2048),@(4097,3072),@(7168,3072),@(7169,4096),@(11264,4096),@(11265,6144),@(23558,6144))) {
    $plan = & $planner -Runtime $Runtime -DisplayDma:$DisplayDma -CpuCount 2 -TotalMiB $case[0] -AvailableMiB 0 -LogicalProcessors 8 -PlanOnly
    if ($plan.InitialMemoryMiB -ne $case[1]) { throw "Incorrect default for $case." }
}
foreach ($case in @(@(1,3000,6144),@(7,10000,2048),@(2,12500,3585),@(2,12500,2047),@(2,12500,16385))) {
    $failed = $false
    try { & $planner -Runtime $Runtime -DisplayDma:$DisplayDma -SettingsMemoryMiB $case[2] -CpuCount $case[0] -LogicalProcessors 6 -TotalMiB 16384 -AvailableMiB $case[1] | Out-Null }
    catch { $failed = $true }
    if (!$failed) { throw "Accepted an unavailable hardware configuration $case." }
}
"Passed $tested exact CPU/memory packet checks, 5 availability checks, 7 default selections and 5 rejection checks."
