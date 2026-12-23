# SPDX-License-Identifier: BSD-2-Clause-Patent
# Test the built CLI in an isolated directory with a local transport stand-in.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Client,[switch]$Baseline)
$ErrorActionPreference='Stop'
$root=Join-Path ([IO.Path]::GetTempPath()) ('WSA-Query-'+[guid]::NewGuid().ToString('N'))
$tools=Join-Path $root 'Platform-Tools'
$log=Join-Path $root 'Queries.txt'
$viewer=Join-Path $root 'Viewer.txt'
$csc=Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$cli=Join-Path $root 'WsaCli.exe'
function Invoke-LaunchCase([string]$Action,[string]$Link,[string]$Target,[int]$Count,[switch]$Pending) {
    foreach ($p in $log,$viewer) {if(Test-Path -LiteralPath $p){Remove-Item -LiteralPath $p}}
    if ($Pending) { [IO.File]::WriteAllText((Join-Path $root 'BootPending.txt'),'1') }
    $info=New-Object Diagnostics.ProcessStartInfo
    $info.FileName=$cli
    $info.Arguments=$Action+' "' + $Link + '"'
    $info.WorkingDirectory=$root
    $info.UseShellExecute=$false
    $info.CreateNoWindow=$true
    $info.RedirectStandardOutput=$true
    $info.RedirectStandardError=$true
    $proc=[Diagnostics.Process]::Start($info)
    $stdout=$proc.StandardOutput.ReadToEndAsync()
    $stderr=$proc.StandardError.ReadToEndAsync()
    if (!$proc.WaitForExit(12000)) {throw 'Test client did not exit.'}
    $rc=$proc.ExitCode
    $proc.Dispose()
    $message=$stderr.GetAwaiter().GetResult()
    [void]$stdout.GetAwaiter().GetResult()
    $lines=@(Get-Content -LiteralPath $log)
    if ($lines.Count -ne $Count) { throw "Expected $Count requests, got $($lines.Count) for $Link." }
    if (!$Baseline -and $lines[-1] -notmatch 'x\$boot = x1 .*exit 0; echo renderer=') {throw 'No boot guard.'}
    if ($Target) {
        if ($rc -ne 0) { throw $message }
        for ($i=0; $i -lt 100 -and !(Test-Path -LiteralPath $viewer); ++$i) {Start-Sleep -Milliseconds 20}
        if ([IO.File]::ReadAllText($viewer) -ne $Target) {throw "Unexpected viewer target $Target."}
    } elseif ($rc -ne 1 -or (Test-Path -LiteralPath $viewer) -or
              $message -notmatch 'Not an installed third-party app') {
        throw ("Unexpected third-party membership check. rc={0}, viewer={1}, err={2}" -f $rc,(Test-Path -LiteralPath $viewer),$message)
    }
    "$Link pending=$([bool]$Pending) queries=$($lines.Count) target=$Target"
}
try {
    [void][IO.Directory]::CreateDirectory($tools)
    Copy-Item -LiteralPath $Client -Destination $cli
    & $csc /nologo /platform:anycpu /target:exe /optimize+ "/out:$tools\adb.exe" (Join-Path $PSScriptRoot 'Test-WSALaunchQuery.cs')
    if ($LASTEXITCODE) {throw 'Transport test build failed.'}
    Copy-Item -LiteralPath "$tools\adb.exe" -Destination "$root\WsaDirectWindow.exe"
    $n=if ($Baseline) {2} else {1}
    Invoke-LaunchCase /launch wsa://net.gsantner.markor net.gsantner.markor/.TestActivity $n
    Invoke-LaunchCase /deeplink 'wsa-client://app-settings/?package=net.gsantner.markor' settings:details:net.gsantner.markor $n
    Invoke-LaunchCase /deeplink 'wsa-client://privacy-settings' settings:privacy $n
    Invoke-LaunchCase /launch 'wsa://invalid.test.notinstalled' '' $n
    Invoke-LaunchCase /launch wsa://net.gsantner.markor net.gsantner.markor/.TestActivity 3 -Pending
    'PASS: launches, settings, missing app, boot in progress.'
} finally {
    foreach($file in 'Platform-Tools\adb.exe','WsaCli.exe','WsaDirectWindow.exe','Queries.txt','Viewer.txt','Client.txt','Error.txt','BootPending.txt'){
        $path=Join-Path $root $file
        if (Test-Path -LiteralPath $path) {Remove-Item -LiteralPath $path}
    }
    foreach ($dir in $tools,$root) {if(Test-Path -LiteralPath $dir){[IO.Directory]::Delete($dir,$false)}}
}
