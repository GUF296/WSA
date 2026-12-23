# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Runtime, [Parameter(Mandatory)][string]$Assets,
      [Parameter(Mandatory)][string]$OutputDirectory)
$ErrorActionPreference='Stop'
$test=Join-Path $OutputDirectory ('WindowTest-'+[guid]::NewGuid().ToString('N'))
$client=Join-Path $test WsaClient
New-Item -ItemType Directory -Path "$client\Platform-Tools","$test\Assets" | Out-Null
foreach ($file in 'WsaClient.exe','WsaDirectWindow.exe','WsaClient.exe.config','WsaDirectWindow.exe.config','VulkanWindow.enabled') {
    Copy-Item -LiteralPath (Join-Path $Runtime $file) -Destination $client
}
Copy-Item -LiteralPath "$Assets\app.ico","$Assets\LatteLogo.png" -Destination "$test\Assets"
$csc="$env:windir\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
& $csc /nologo /target:exe /optimize+ "/out:$client\Platform-Tools\adb.exe" "$PSScriptRoot\Test-WSAWindowLaunch.cs" "$PSScriptRoot\WsaDirectFrame.cs"
if ($LASTEXITCODE) { throw 'Failed to build the test transport.' }
foreach ($mode in 'native','software','exit') {
    $info=[Diagnostics.ProcessStartInfo]::new("$client\WsaClient.exe",'/launch wsa://net.gsantner.markor')
    $info.UseShellExecute=$false
    $info.WorkingDirectory=$client
    $info.EnvironmentVariables['WSA_TEST_HANDOFF']=$mode
    $time=[Diagnostics.Stopwatch]::StartNew()
    $process=[Diagnostics.Process]::Start($info)
    $caption=$null
    do {
        $process.Refresh()
        if ($process.MainWindowTitle) { $caption=$process.MainWindowTitle }
        if ($process.WaitForExit(45)) { break }
    } while ($time.ElapsedMilliseconds -lt 17000)
    $elapsed=$time.ElapsedMilliseconds
    if (!$process.HasExited) { throw "Timeout waiting for $mode handoff." }
    $log=Get-ChildItem "$env:LOCALAPPDATA\WSA\AppRuns" -Filter "*-$($process.Id).log" | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (!$log) { throw "No viewer log for $mode." }
    Start-Sleep -Milliseconds 1050
    $data=Get-Content -LiteralPath $log.FullName -Raw
    if (!$caption -or $data -notmatch 'TEST-CLOAK-BEFORE 1') { throw "Missing loading window or uncloaked viewer. $($log.FullName)" }
    if ($mode -eq 'exit') {
        if ($process.ExitCode -ne 1 -or $data -match 'FIRST-FRAME-OBSERVED') { throw 'Early exit was not reported.' }
    } else {
        if ($process.ExitCode -ne 0 -or $data -notmatch "FIRST-FRAME-OBSERVED \d+ ms $mode" -or
            $data -notmatch 'TEST-CLOAK-AFTER 0' -or $elapsed -lt 850) { throw "Invalid $mode handoff. $($log.FullName)" }
    }
    [pscustomobject]@{ Mode=$mode; Title=$caption; Exit=$process.ExitCode; ElapsedMs=$elapsed; Log=$log.FullName }
    $process.Dispose()
}
