# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([string]$Launcher = (Join-Path $PSScriptRoot 'Start-WSA.ps1'))
$ErrorActionPreference='Stop'
$source=[IO.File]::ReadAllText((Get-Item -LiteralPath $Launcher).FullName)
# Test only the argument/return path. Never instantiate the desktop shell,
# start a process, request elevation, open a disk or load a guest driver.
$begin=$source.IndexOf('trap {',[StringComparison]::Ordinal)
$end=$source.IndexOf('if ($Headless -and ($Background',[StringComparison]::Ordinal)
$pre=$source.IndexOf('if (!$ShowPlan -and !$principal.IsInRole',[StringComparison]::Ordinal)
$post=$source.IndexOf('$results = Join-Path $PSScriptRoot',[StringComparison]::Ordinal)
if ($begin -lt 0 -or $end -le $begin -or $pre -le $end -or $post -le $pre) { throw 'Unexpected launcher sections.' }
$trapBlock=$source.Substring($begin,$end-$begin)
$launch=$source.Substring($pre,$post-$pre)
$launch=$launch.Replace('if (!$ShowPlan -and !$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {','if ($true) {')
$launch=[regex]::Replace($launch,'(?m)^ +\$shell = New-Object -ComObject .+$','        throw "Unexpected desktop COM activation."')
$launch=[regex]::Replace($launch,'(?m)^ +Start-Process -FilePath \$legacy -ArgumentList \$launchArguments .+$','            throw [ComponentModel.Win32Exception]::new(1223)')
$trapBlock=[regex]::Replace($trapBlock,'(?m)^ +\[System.Windows.MessageBox\]::Show.+$','            throw "Unexpected second error dialog."')
if ($launch -match 'Start-Process|New-Object -ComObject' -or $trapBlock -match '\[System.Windows.MessageBox\]::Show') {
    throw 'Cannot isolate the launcher for testing.'
}
$root=Join-Path $env:TEMP ('WSA-RequestTest-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root|Out-Null
$id=[guid]::NewGuid().ToString('N')
$file=Join-Path $root 'Request.ps1'
$failed=Join-Path $root "AppRuns\$id.failed"
$fixture=@'
param([guid]$RequestId)
$ErrorActionPreference='Stop'
$Background=$DesktopRequest=$vulkan=$true
$diskPath='guest-copy'
$CpuCount=2
$MemoryMiB=6144
'@
try {
    [IO.File]::WriteAllText($file,($fixture+[Environment]::NewLine+$trapBlock+$launch),[Text.Encoding]::UTF8)
    try { & $file -RequestId $id } catch { $caught=$_.Exception.Message }
    if (!$caught -or !(Test-Path -LiteralPath $failed) -or
        [IO.File]::ReadAllText($failed) -notmatch 'Windows.*Android') { throw "Cancellation not propagated. $caught" }
    'PASS: simulated Windows cancellation 1223 was reported to the requesting client.'
} finally {
    if (Test-Path -LiteralPath $failed) { Remove-Item -LiteralPath $failed }
    if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    $appRuns=Join-Path $root 'AppRuns'
    if (Test-Path -LiteralPath $appRuns) { Remove-Item -LiteralPath $appRuns }
    Remove-Item -LiteralPath $root
}
