# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run only as an explicit, single-session test. Never used by the installed client.
[CmdletBinding()]
param([switch]$Separate2GiBTest,[switch]$ShowPlan)
$ErrorActionPreference='Stop'
$root=Join-Path $env:USERPROFILE 'Desktop\WSA'
$launcher=Join-Path $root 'Start-WSADmaTest.ps1'
$disk=Join-Path $root 'Validation\VirtIO3D\Android-21\Android-test.raw'
$log=Join-Path $root 'Validation\ZeroCopy\ExternalMemoryProbe\OptimalRenderer\Diagnosis.log'
$shell=Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
function Write-Result([string]$Text) {
    Add-Content -LiteralPath $log -Value ("{0:o} {1}" -f (Get-Date),$Text) -Encoding UTF8
}
function Find-Run {
    (Get-ChildItem (Join-Path $root 'Runs') -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
}
function Test-Occupied {
    $service=Get-Service -Name PianoGunyahRmProbeGpu -ErrorAction SilentlyContinue
    return (($null -ne $service -and $service.Status -ne 'Stopped') -or
        ($null -ne (Get-Process WsaAdbBridge -ErrorAction SilentlyContinue)))
}
$tests = @(6144)
if ($Separate2GiBTest) { $tests += 2048 }
foreach ($size in $tests) {
    $plan=& $launcher -Background -ProducerWindow -TestDisplayDma -ReuseProducerWindow -OptimalWindow -TraceGraphicsMemory -CpuCount 2 -MemoryMiB $size -Disk $disk -ShowPlan
    if (!$plan.OptimalWindow -or $plan.Disk -ne $disk -or $plan.InitialMemoryMiB -ne $size -or
        $plan.AttemptsMiB.Count -ne 1 -or $plan.DmaPoolMiB -ne 384) { throw 'Unexpected guest plan.' }
    if ($ShowPlan) { $plan; continue }
    if (Test-Occupied) { throw 'Guest already active.' }
    $previous=Find-Run
    $id=[guid]::NewGuid().ToString('N')
    Write-Result "Starting independent test RAM=$size request=$id"
    & $shell -NoProfile -ExecutionPolicy Bypass -File $launcher -Background -ProducerWindow -TestDisplayDma -ReuseProducerWindow -OptimalWindow -TraceGraphicsMemory -CpuCount 2 -MemoryMiB $size -Disk $disk -RequestId $id
    $rc=$LASTEXITCODE
    $run=Find-Run
    if (!$run -or $run -eq $previous) { Write-Result "No new run, exit=$rc"; exit 1 }
    $report=Get-Content -LiteralPath (Join-Path $run 'Android.json') -Raw | ConvertFrom-Json
    $resources=Get-Content -LiteralPath (Join-Path $run 'Resources.json') -Raw | ConvertFrom-Json
    $g=$report.Guest
    Write-Result "Finished $run stage=$($g.Stage) status=$($g.NtStatus) cleanup=$($g.CleanupNtStatus) calls=$($g.RunCalls)"
    if (!$rc -or !$Separate2GiBTest -or $size -ne 6144) { exit $rc }
    if (!$report.FinishedAt -or $report.Error -or $report.CleanupErrors.Count -or
        $g.Quarantined -ne $false -or $g.CleanupNtStatus -ne '0x00000000' -or $g.RunCalls -ne 0 -or
        $g.Stage -ne 'SCM assign' -or $g.NtStatus -ne '0xC0000186' -or
        $resources.InitialMemoryMiB -ne 6144 -or $resources.Disk -ne $disk -or
        !(Select-String -LiteralPath (Join-Path $run 'Launch.log') -SimpleMatch $id -Quiet)) {
        Write-Result 'Unexpected result or incomplete cleanup, stopping.'
        exit 1
    }
    Start-Sleep -Seconds 2
}
