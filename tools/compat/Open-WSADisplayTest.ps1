# SPDX-License-Identifier: BSD-2-Clause-Patent
# Place next to Start-WSADmaTest.ps1 and Open-WSADmaApp.ps1 in the WSA directory.
[CmdletBinding()]
param(
    [ValidatePattern('^[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+$')][string] $Package = 'net.gsantner.markor',
    [string] $Title = 'Markor',
    [switch] $OptimalWindow,
    [switch] $ShowPlan
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$start = Join-Path $root 'Start-WSADmaTest.ps1'
$open = Join-Path $root 'Open-WSADmaApp.ps1'
$disk = Join-Path $root 'Validation\VirtIO3D\Android-21\Android-test.raw'
$adb = Join-Path $root 'Platform-Tools\adb.exe'
$guest = @('-P','15037','-s','127.0.0.1:15555')
$params = @{
    Disk=$disk; CpuCount=2; MemoryMiB=6144; Background=$true
    ProducerWindow=$true; TestDisplayDma=$true; ReuseProducerWindow=$true
    OptimalWindow=[bool]$OptimalWindow; TraceGraphicsMemory=[bool]$OptimalWindow
}
$plan = & $start @params -ShowPlan
if ($ShowPlan) { return $plan }
if ((Get-Content -LiteralPath (Join-Path $root 'WSA.vulkan.direct')) -notcontains $Package) {
    throw 'This app is not configured for a direct Vulkan window.'
}
function Get-TestRun {
    $latest = Get-ChildItem -LiteralPath (Join-Path $root 'Runs') -Directory |
        Sort-Object Name -Descending | Select-Object -First 1
    if ($latest) { return $latest.FullName }
}
function Test-ActiveRun([string] $Directory) {
    if (!$Directory) { return $false }
    $file = Join-Path $Directory 'Resources.json'
    if (!(Test-Path -LiteralPath $file)) { return $false }
    # The host writes this record between creating the run directory and starting ADB.
    try { $live = Get-Content -LiteralPath $file -Raw | ConvertFrom-Json }
    catch { return $false }
    return ($live.ReuseProducerWindow -and $live.Disk -eq $disk -and
        $live.RendererDll -eq $plan.RendererDll -and $live.DmaPoolMiB -eq 384 -and
        $live.BootPackets[0] -eq $plan.BootPackets[0])
}
$previous = Get-TestRun
$service = Get-Service -Name PianoGunyahRmProbeGpu -ErrorAction SilentlyContinue
$running = ($service -and $service.Status -ne 'Stopped')
if ($running -and !(Test-ActiveRun $previous)) {
    throw 'Another Android guest is running. It was left untouched.'
}
$hostProcess = $null
$request = [guid]::NewGuid().ToString('N')
$failure = Join-Path $root "AppRuns\$request.failed"
if (!$running) {
    if (!$plan.CanAllocateNow) { throw 'Not enough free host memory for the 6 GiB test guest.' }
    $ps = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
    $launch = @('-NoProfile','-ExecutionPolicy','Bypass','-File',('"{0}"' -f $start),
        '-Background','-ProducerWindow','-TestDisplayDma','-ReuseProducerWindow',
        '-CpuCount','2','-MemoryMiB','6144','-Disk',('"{0}"' -f $disk),'-RequestId',$request)
    if ($OptimalWindow) { $launch += @('-OptimalWindow','-TraceGraphicsMemory') }
    $hostProcess = Start-Process -FilePath $ps -Verb RunAs -WindowStyle Hidden -ArgumentList $launch -PassThru
}
$deadline = [DateTime]::UtcNow.AddSeconds(180)
do {
    if ($hostProcess -and (Test-Path -LiteralPath $failure -PathType Leaf)) {
        $reason = [IO.File]::ReadAllText($failure)
        if ($reason) { throw $reason }
    }
    if ($hostProcess -and $hostProcess.HasExited) {
        if (Test-Path -LiteralPath $failure -PathType Leaf) { throw [IO.File]::ReadAllText($failure) }
        throw "Android host exited with code $($hostProcess.ExitCode). See $(Get-TestRun)."
    }
    $current = Get-TestRun
    if (($running -or $current -ne $previous) -and (Test-ActiveRun $current)) {
        $devices = & $adb -P 15037 devices
        if ($devices -match '^127\.0\.0\.1:15555\s+device$') {
            if ((& $adb @guest shell getprop sys.boot_completed) -eq '1') {
                & $open -TestNativeReader -Package $Package -Title $Title
                return
            }
        } else {
            & $adb -P 15037 connect 127.0.0.1:15555 | Out-Null
        }
    }
    Start-Sleep -Seconds 1
} while ([DateTime]::UtcNow -lt $deadline)
throw 'The display test guest did not become ready. No other guest was started.'
