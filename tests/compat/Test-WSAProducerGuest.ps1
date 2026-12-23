# SPDX-License-Identifier: BSD-2-Clause-Patent
# With no switches this checks the plan only. -Run is for an attended UAC session.
[CmdletBinding()]
param(
    [string]$Root = "$env:USERPROFILE\Desktop\WSA",
    [switch]$Run,
    [ValidateRange(6,40)][int]$Seconds=12
)
$ErrorActionPreference='Stop'
$launcher=Join-Path $Root 'Start-WSAProducer.ps1'
$disk=Join-Path $Root 'Validation\VirtIO3D\Android-21\Android-test.raw'
$adb=Join-Path $Root 'Platform-Tools\adb.exe'
$marker=Join-Path $Root 'WSA.vulkan.direct'
$measure=Join-Path $PSScriptRoot 'Measure-WSAMarkor.ps1'
$guest=@('-P','15037','-s','127.0.0.1:15555')
$start=@{ Background=$true; ProducerWindow=$true; CpuCount=2; MemoryMiB=6144; Disk=$disk }
$plan=& $launcher @start -ShowPlan
if(!$plan.ProducerWindow -or $plan.CpuCount -ne 2 -or $plan.DmaPoolMiB -ne 128 -or
   $plan.InitialMemoryMiB -ne 6144 -or $plan.Disk -ne $disk -or
   $plan.RendererDll -ne (Join-Path $Root 'Runtime-Vulkan\Renderer-Producer\gfxstream_backend.dll') -or
   $plan.BootPackets[0] -ne (Join-Path $Root 'Runtime-Vulkan\Profiles\Android-2C-6144.json')){
    throw 'Unexpected producer test plan.'
}
if(!(Test-Path -LiteralPath $measure) -or !(Test-Path -LiteralPath "$Root\Validation\Vulkan-Scheduling\MeasureDesktop.exe") -or
   !(Get-Content -LiteralPath $marker | Where-Object { $_.Trim() -eq 'net.gsantner.markor' })) {
    throw 'Markor direct display or the measurement tools are unavailable.'
}
$binary=[Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($plan.RendererDll))
if(!$binary.Contains('WSA producer present') -or $binary.Contains('WSA probe complete')){
    throw 'A guest test requires the real producer renderer without a synthetic source.'
}
$binary=$null
$service=Get-Service PianoGunyahRmProbeGpu -ErrorAction SilentlyContinue
$busy=[bool]($service -and $service.Status -ne 'Stopped')
if(!$Run) {
    $plan | Add-Member NoteProperty GuestAlreadyRunning $busy -PassThru
    return
}
if($busy) { throw 'An existing guest owns the GPU service. It has been left running.' }
if(!$plan.CanAllocateNow) { throw 'Insufficient free memory for the selected 6144 MiB guest.' }
$principal=[Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Start the test from a normal desktop session so the Markor window stays in that session.'
}
$old=(Get-ChildItem "$Root\Runs" -Directory | Sort-Object Name -Descending | Select-Object -First 1).Name
$req=[guid]::NewGuid()
$failure=Join-Path $Root ('AppRuns\'+$req.ToString('N')+'.failed')
& $launcher @start -RequestId $req
$deadline=[DateTime]::UtcNow.AddSeconds(270)
$ready=$false
do {
    Start-Sleep -Seconds 2
    if(Test-Path -LiteralPath $failure){throw (Get-Content -LiteralPath $failure -Raw)}
    $runDir=Get-ChildItem "$Root\Runs" -Directory | Where-Object Name -gt $old | Sort-Object Name -Descending | Select-Object -First 1
    if(!$runDir){continue}
    $settingsLog=Join-Path $runDir.FullName 'Settings.log'
    if(!(Test-Path -LiteralPath $settingsLog) -or
       !(Select-String -LiteralPath $settingsLog -SimpleMatch 'Android HWUI renderer: skiavk' -Quiet)){continue}
    if(!((& $adb -P 15037 devices) -match '^127\.0\.0\.1:15555\s+device$')){continue}
    if((& $adb @guest shell getprop sys.boot_completed) -eq '1') { $ready=$true; break }
} while([DateTime]::UtcNow -lt $deadline)
if(!$ready) { throw "The guest did not reach ADB, Skia Vulkan and boot completion. Check Android.live-serial.txt and ProducerBoot.log in $($runDir.FullName)." }
$gpu=Join-Path $runDir.FullName 'GPU.log'
if(!(Select-String -LiteralPath $gpu -SimpleMatch 'VirtIO GPU renderer mode 4' -Quiet)){
    throw "Independent native windows are unavailable. See $gpu."
}
& (Join-Path $Root 'Open-WSAApp.ps1') -Package net.gsantner.markor -Title Markor | Out-Null
$settle=[DateTime]::UtcNow.AddSeconds(12)
do {
    Start-Sleep -Milliseconds 300
    $viewer=Get-Process WsaDirectWindow -ErrorAction SilentlyContinue | Where-Object MainWindowTitle -eq 'Markor'
} until($viewer -or [DateTime]::UtcNow -ge $settle)
if(!$viewer){throw 'No independent Markor window.'}
$reports=foreach($size in @(@(875,616),@(1295,989),@(875,616))){
    $offset=(Get-Item -LiteralPath $gpu).Length
    $result=& $measure -Root $Root -Width $size[0] -Height $size[1] -Seconds $Seconds -KeepVisible
    $stream=[IO.File]::Open($gpu,'Open','Read','ReadWrite')
    try {
        [void]$stream.Seek($offset,'Begin')
        $reader=[IO.StreamReader]::new($stream)
        $lines=$reader.ReadToEnd().Split([char]10)
        $reader.Dispose()
    } finally { $stream.Dispose() }
    $evidence=@($lines | Where-Object {$_ -match 'WSA (producer present|fallback present|AHB sync)|VK_TIMEOUT|VK_ERROR_DEVICE_LOST'})
    $evidence | Set-Content -LiteralPath (Join-Path $result.Artifacts 'producer.log') -Encoding UTF8
    [pscustomobject]@{
        Size=($size -join 'x')
        ProducerObserved=[bool]($evidence -match 'WSA producer present')
        FallbackObserved=[bool]($evidence -match 'WSA fallback present|producer present failed')
        VulkanError=[bool]($evidence -match 'VK_TIMEOUT|VK_ERROR_DEVICE_LOST')
        Measurement=$result
    }
}
$reports | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $runDir.FullName 'Markor-Producer.json') -Encoding UTF8
$reports

