# SPDX-License-Identifier: BSD-2-Clause-Patent
# PowerShell 7 development test. Only reads the PGV and its overlays.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$HostCore,
    [Parameter(Mandatory)][string]$Runtime,
    [Parameter(Mandatory)][string]$OutputPath
)
$ErrorActionPreference = 'Stop'
Add-Type -Path (Get-Item -LiteralPath $HostCore).FullName
if (!('WsaPacketComparison' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
public static class WsaPacketComparison {
    public static bool Equal(byte[] a, byte[] b) { return a.AsSpan().SequenceEqual(b); }
}
'@
}
$profiles = @((Get-Item -LiteralPath "$Runtime\Android-2C-2048.pgv")) +
    @(Get-ChildItem -LiteralPath "$Runtime\Profiles","$Runtime\Profiles-Display" -File -Filter 'Android-*.json')
$report = foreach ($p in $profiles) {
    if ($p.BaseName -notmatch '^Android-([1-8])C-(\d+)$') { throw "Unknown profile $p." }
    $cpu = [int]$Matches[1]
    $memory = [int]$Matches[2]
    $large = $p.Directory.Name -eq 'Profiles-Display'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $packet = [Wsa.Host.BootProfile]::Load($Runtime, $cpu, $memory, $large)
    $sw.Stop()
    if ($p.Extension -eq '.pgv') {
        $reference = [IO.File]::ReadAllBytes($p.FullName)
    } else {
        $reference = & "$PSScriptRoot\Read-WSABootPacket.ps1" -Path $p.FullName
    }
    if (![WsaPacketComparison]::Equal($packet,$reference)) { throw "Driver input differs for $p." }
    [pscustomobject]@{ Cpu=$cpu; MemoryMiB=$memory; DisplayDma=$large; PacketBytes=$packet.Length
        BuildMs=[Math]::Round($sw.Elapsed.TotalMilliseconds,1); Matches=$true }
    $packet = $null
    $reference = $null
}
ConvertTo-Json -InputObject @($report) | Set-Content -LiteralPath $OutputPath -Encoding utf8
"Matched $($report.Count) driver inputs without starting a VM."
