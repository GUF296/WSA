# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([ValidateSet(128, 512, 1024, 2048)][int] $MemoryMiB = 2048)

$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'Driver-Live\Run-PianoGunyahRmProbe.ps1'
$prefix = "AndroidBootFixture-$MemoryMiB"
$packet = Join-Path $PSScriptRoot "$prefix.pgv"
$log = Join-Path $PSScriptRoot "Results\$prefix.json"
$legacyPowerShell = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
New-Item -ItemType Directory -Path (Split-Path -Parent $log) -Force | Out-Null
& $legacyPowerShell -NoProfile -ExecutionPolicy Bypass -File $runner -GuestPacket $packet -ResultPath $log | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Gunyah test failed. See $log." }
$serial = [IO.Path]::ChangeExtension($log, 'serial.txt')
if (!(Test-Path -LiteralPath $serial) -or
    !(Select-String -LiteralPath $serial -SimpleMatch 'PIANO_ANDROID_BOOT_CONTRACT_OK' -Quiet)) {
    throw "Guest did not validate the Android launch data. See $log."
}
"Android launch data and Gunyah resource cleanup passed. See $log."
