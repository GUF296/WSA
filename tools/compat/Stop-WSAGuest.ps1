# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $AdbPath,
    [Parameter(Mandatory)][ValidateRange(1024,65535)][int[]] $AdbPort,
    [ValidateSet('PianoGunyahRmProbeLive','PianoGunyahRmProbeGpu')][string] $Driver = 'PianoGunyahRmProbeLive'
)

$ErrorActionPreference = 'Stop'
function Test-GuestDriverActive {
    $service = Get-Service -Name $driver -ErrorAction SilentlyContinue
    return ($service -and $service.Status -ne 'Stopped')
}

if (!(Test-GuestDriverActive)) { return }
$deadline = [DateTime]::UtcNow.AddSeconds(20)
$requested = $false
do {
    foreach ($port in $AdbPort) {
        $guest = @('-P','15037','-s',"127.0.0.1:$port")
        $previous = $ErrorActionPreference
        try {
            $ErrorActionPreference = 'Continue'
            if ((& $AdbPath @guest get-state 2>$null) -eq 'device') {
                & $AdbPath @guest shell su 0 setprop sys.powerctl shutdown 2>$null
                if ($LASTEXITCODE -eq 0) {
                    $requested = $true
                    break
                }
            } else {
                & $AdbPath -P 15037 connect "127.0.0.1:$port" 2>$null | Out-Null
            }
        } finally {
            $ErrorActionPreference = $previous
        }
    }
    if ($requested) { break }
    if (!(Test-GuestDriverActive)) { return }
    Start-Sleep -Milliseconds 500
} while ([DateTime]::UtcNow -lt $deadline)
if (!$requested) { throw 'Could not request shutdown through the Gunyah guest ADB connection.' }

Write-Output 'Android accepted the power-off request.'
$deadline = [DateTime]::UtcNow.AddSeconds(35)
while (Test-GuestDriverActive) {
    if ([DateTime]::UtcNow -ge $deadline) {
        throw 'Android accepted shutdown, but the Gunyah driver has not finished cleaning up.'
    }
    Start-Sleep -Milliseconds 500
}
Write-Output 'The Gunyah guest has stopped and its live driver is unloaded.'
