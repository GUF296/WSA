# SPDX-License-Identifier: BSD-2-Clause-Patent
# No VM or UAC. Test the compiled launcher's options and guest matching
# against a plan and disposable JSON fixtures. Never open the virtual disk.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Client,
    [string]$Root="$env:USERPROFILE\Desktop\WSA",
    [string]$OutputDirectory=(Join-Path $env:TEMP ('WSA-Optimal-' + [guid]::NewGuid().ToString('N')))
)
$ErrorActionPreference = 'Stop'
$clientPath = (Get-Item -LiteralPath $Client).FullName
$test = [Reflection.Assembly]::LoadFrom($clientPath).GetType('WsaOptimalTest',$true)
$options = $test.GetMethod('StartOptions',[Reflection.BindingFlags]'NonPublic,Static').Invoke($null,@($Root))
$verify = $test.GetMethod('CheckActiveGuest',[Reflection.BindingFlags]'NonPublic,Static')
$entry = Join-Path $Root 'Open-WSADisplayTest.ps1'
$plan = & $entry -ShowPlan -OptimalWindow
$baseline = & $entry -ShowPlan
if (!$plan.OptimalWindow -or !$plan.ProducerWindow -or !$plan.ReuseProducerWindow -or
    $baseline.OptimalWindow -or $baseline.RendererDll -eq $plan.RendererDll -or
    $options -notmatch ' -OptimalWindow ' -or $options -notlike '* -CpuCount 2 -MemoryMiB 6144 *' -or
    !$options.EndsWith((' -Disk "{0}"' -f $plan.Disk)) -or $plan.AttemptsMiB.Count -ne 1 -or
    $plan.Disk -ne (Join-Path $Root 'Validation\VirtIO3D\Android-21\Android-test.raw')) {
    throw 'Isolated boot configuration mismatch.'
}
$fixture = [IO.Path]::GetFullPath($OutputDirectory)
$run = Join-Path $fixture 'Runs\20261222-111111-111'
[void][IO.Directory]::CreateDirectory($run)
$file = Join-Path $run 'Resources.json'
$good = [ordered]@{
    Disk=$plan.Disk.Replace($Root,$fixture); RendererDll=$plan.RendererDll.Replace($Root,$fixture)
    InitialMemoryMiB=$plan.InitialMemoryMiB; CpuCount=$plan.CpuCount
    OptimalWindow=$plan.OptimalWindow; DmaPoolMiB=$plan.DmaPoolMiB
}
function Test-GuestMatch([string]$Serial, [bool]$Expected) {
    $accepted=$true
    try { [void]$verify.Invoke($null,@($fixture,$Serial)) }
    catch {
        if ($_.Exception.GetBaseException() -isnot [InvalidOperationException]) { throw }
        $accepted=$false
    }
    if ($accepted -ne $Expected) { throw "Incorrect guest match. Expected $Expected." }
}
$good | ConvertTo-Json | Set-Content -LiteralPath $file -Encoding UTF8
Test-GuestMatch '127.0.0.1:15555' $true
Test-GuestMatch '127.0.0.1:58526' $false
$invalid = @{ Disk='Android.raw'; RendererDll='alternate.dll'; InitialMemoryMiB=4096; CpuCount=1; DmaPoolMiB=128; OptimalWindow=$false }
foreach($key in $invalid.Keys) {
    $bad=@{} + $good
    $bad[$key]=$invalid[$key]
    $bad | ConvertTo-Json | Set-Content -LiteralPath $file -Encoding UTF8
    Test-GuestMatch '127.0.0.1:15555' $false
}
$good | ConvertTo-Json | Set-Content -LiteralPath $file -Encoding UTF8
"PASS: isolated Markor launch plan, matching guest and seven nonmatching cases."
