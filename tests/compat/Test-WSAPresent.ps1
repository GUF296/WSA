# SPDX-License-Identifier: BSD-2-Clause-Patent
# Windows PowerShell 5.1, ARM64. Does not start Android or a driver.
[CmdletBinding()]
param(
    [string] $Renderer = "$env:USERPROFILE\Desktop\WSA\Runtime-Vulkan\Renderer\gfxstream_backend.dll",
    [ValidateRange(8,10000)][int] $FrameCount = 240,
    [string[]] $Sizes = @('875x616:upload','1295x989:1365x1058:upload','1920x1080:upload',
        '2560x1440:upload','3200x2136:upload','4096x2160:2048x1080:upload',
        '4096x240:1536x240:upload','240x4096:240x1536:upload','240x240:upload','875x616:upload'),
    [string] $OutputDirectory = (Join-Path $env:TEMP ('WsaPresent-' + [guid]::NewGuid().ToString('N'))),
    [string] $AppWindow,
    [switch] $CheckVisibility,
    [switch] $SingleBuffer,
    [switch] $RotateBuffers,
    [ValidateSet(4,8)][int] $RotationCount = 8,
    [switch] $OptimalProbe,
    [switch] $AhbLeaseProbe,
    [switch] $SampledProbe,
    [ValidateSet(0,250,600,950)][int] $FencePollUs = 0,
    [switch] $RecreateSurface,
    [switch] $DisableMapped,
    [switch] $ControlOnly
)
$ErrorActionPreference = 'Stop'
if ($SingleBuffer -and $RotateBuffers) { throw 'Choose one buffer sequence.' }
if ($SampledProbe -and (!$AhbLeaseProbe -or $OptimalProbe)) {
    throw 'The sampled consumer probe requires -AhbLeaseProbe with a linear producer.'
}
if ($FencePollUs -and !$AhbLeaseProbe) { throw 'Fence polling requires -AhbLeaseProbe.' }
if ($AhbLeaseProbe -and ($DisableMapped -or $ControlOnly -or $AppWindow)) {
    throw 'AHB checks require the native mapped display probe.'
}
if ($AppWindow) {
    $AppWindow = (Get-Item -LiteralPath $AppWindow).FullName
    if (!$PSBoundParameters.ContainsKey('Sizes')) {
        $Sizes = @('875x731:upload','1295x989:1365x1058:upload','2560x1440:upload','991x1397:upload','875x731:upload')
    }
}
if (!$ControlOnly) {
    $Renderer = (Get-Item -LiteralPath $Renderer -ErrorAction Stop).FullName
    if (!$Sizes.Count) { throw 'Supply at least one size.' }
    foreach ($size in $Sizes) {
        if ($size -cnotmatch '^\d+x\d+(?::\d+x\d+)?(?::upload)?$') { throw "Invalid size $size." }
    }
}
$dest = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $dest -Force | Out-Null
$compiler = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
$assembly = Join-Path $dest 'Test-WSAPresent.exe'
$sources = 'WsaGfxstream.cs','WsaGfxstreamBridge.cs','WsaDirectFrame.cs','WsaDisplayPresenter.cs','Test-WSAPresent.cs','Test-WSAWindowLink.cs' |
    ForEach-Object { Join-Path $PSScriptRoot $_ }
& $compiler /nologo /platform:anycpu /optimize+ /codepage:65001 "/out:$assembly" /reference:System.Windows.Forms.dll /reference:System.Drawing.dll @sources
if ($LASTEXITCODE) { throw 'Failed to compile the display probe.' }
# A standalone AnyCPU executable can run under x64 emulation. Use the native
# Windows PowerShell host and isolate the renderer and its environment here.
$config = [ordered]@{
    Renderer=$Renderer; FrameCount=$FrameCount; Sizes=$Sizes
    Mapped=(!$DisableMapped); ControlOnly=[bool]$ControlOnly
    AppWindow=$AppWindow; CheckVisibility=[bool]$CheckVisibility
    SingleBuffer=[bool]$SingleBuffer; Recreate=[bool]$RecreateSurface
    RotateBuffers=[bool]$RotateBuffers; RotationCount=$RotationCount; OptimalProbe=[bool]$OptimalProbe
    AhbLeaseProbe=[bool]$AhbLeaseProbe; SampledProbe=[bool]$SampledProbe; FencePollUs=$FencePollUs
}
$config | ConvertTo-Json | Set-Content -Encoding UTF8 -LiteralPath (Join-Path $dest 'test.json')
$child = Join-Path $dest 'RunProbe.ps1'
@'
$ErrorActionPreference = 'Stop'
$config = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'test.json') -Raw | ConvertFrom-Json
$env:VK_LOADER_DEBUG = 'error'
$env:WSA_TEST_VIEWER = $config.AppWindow
$env:WSA_TEST_SINGLE_BUFFER = if ($config.SingleBuffer) { '1' } else { '0' }
$env:WSA_TEST_ROTATE_BUFFERS = if ($config.RotateBuffers) { '1' } else { '0' }
$env:WSA_TEST_ROTATION_COUNT = [string]$config.RotationCount
$env:WSA_TEST_SF_SAMPLED = if ($config.SampledProbe) { '1' } else { '0' }
$env:GFXSTREAM_GUNYAH_FENCE_POLL_US = [string]$config.FencePollUs
if ($config.AhbLeaseProbe) {
    $env:GFXSTREAM_GUNYAH_PRODUCER_WINDOW = '1'
    $env:GFXSTREAM_GUNYAH_AHB_LEASE = '1'
    $env:GFXSTREAM_GUNYAH_REUSE_WINDOW = '0'
    $env:WSA_TEST_OPTIMAL = '0'
    $env:WSA_TEST_LAZY = '0'
}
if ($config.OptimalProbe) {
    $env:GFXSTREAM_GUNYAH_PRODUCER_WINDOW = '1'
    $env:GFXSTREAM_GUNYAH_OPTIMAL_WINDOW = '1'
    $env:GFXSTREAM_GUNYAH_REUSE_WINDOW = '1'
    $env:GFXSTREAM_GUNYAH_TRACE_MEMORY = '1'
    $env:WSA_TEST_OPTIMAL = '1'
    $env:WSA_TEST_LAZY = '1'
}
$env:WSA_TEST_RECREATE = if ($config.Recreate) { '1' } else { '0' }
$env:WSA_TEST_VISIBLE = if ($config.CheckVisibility) { '1' } else { '0' }
$env:GFXSTREAM_GUNYAH_LINEAR_COLORBUFFER = if ($config.Mapped) { '1' } else { '0' }
[void][Reflection.Assembly]::LoadFrom((Join-Path $PSScriptRoot 'Test-WSAPresent.exe'))
if ($config.ControlOnly) { exit [WsaGraphicsProbe]::Main([string[]]@('control')) }
exit [WsaGraphicsProbe]::Main([string[]](@($config.Renderer,$config.FrameCount)+$config.Sizes))
'@ | Set-Content -Encoding UTF8 -LiteralPath $child
$log = Join-Path $dest 'present.txt'
$errors = Join-Path $dest 'renderer.log'
$ps = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$probe = Start-Process -FilePath $ps -ArgumentList @('-NoProfile','-ExecutionPolicy','Bypass','-STA','-File',('"{0}"' -f $child)) -WindowStyle Hidden -PassThru -RedirectStandardOutput $log -RedirectStandardError $errors
try {
    $timeout = [int][math]::Min(1800000,30000 + 100.0 * $Sizes.Count * $FrameCount)
    if (!$probe.WaitForExit($timeout)) {
        $probe.Kill()
        throw "Display test timed out. See $errors."
    }
    Get-Content -LiteralPath $log
    if ($probe.ExitCode) {
        Get-Content -LiteralPath $errors -Tail 12
        throw "Display probe exited with $($probe.ExitCode). See $errors."
    }
    if (!$ControlOnly) {
        $results = @(Select-String -LiteralPath $log -Pattern ' post/s=')
        if ($results.Count -ne $Sizes.Count) { throw "Incomplete measurements. See $log." }
        if ($AhbLeaseProbe) {
            $marker = if ($OptimalProbe) { 'WSA deferred AHB reacquire verified' } else { 'WSA AHB check id=' }
            $verified = @(Select-String -LiteralPath $errors -SimpleMatch $marker)
            $buffers = if ($SingleBuffer) { 1 } elseif ($RotateBuffers) { $RotationCount } else { 2 }
            if ($verified.Count -lt $Sizes.Count * $buffers) {
                throw "Missing per-buffer AHB checks ($($verified.Count)). See $errors."
            }
            if ($SampledProbe) {
                $sampleChecks = @(Select-String -LiteralPath $errors -Pattern 'WSA SF test size=(\d+x\d+) frames=12 layouts=2 ')
                $expected = @($Sizes | ForEach-Object { ($_ -split ':')[0] })
                $actual = @($sampleChecks | ForEach-Object { $_.Matches[0].Groups[1].Value })
                if (($actual -join ',') -ne ($expected -join ',')) {
                    throw "Missing or out-of-order sampled texture checks. See $errors."
                }
            }
        }
        if ($OptimalProbe) {
            $checks = @(Select-String -LiteralPath $errors -Pattern 'WSA probe RGBA, padded rows and retirement verified .* lazy=1')
            if (!$checks.Count -or !(Select-String -LiteralPath $errors -SimpleMatch 'source=optimal' -Quiet)) {
                throw "The synthetic optimal producer path was not exercised. See $errors."
            }
        }
        if (!$DisableMapped -and !$OptimalProbe -and !(Select-String -LiteralPath $errors -SimpleMatch 'source=mapped' -Quiet)) {
            Write-Warning "No native mapped posts were logged. Check $errors."
        }
    }
    "Host test artifacts in $dest"
} finally { $probe.Dispose() }
