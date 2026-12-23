# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Runtime,
    [Parameter(Mandatory)][string]$OutputPath,
    [ValidatePattern('^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z][A-Za-z0-9_]*)+$')]
    [string]$Package = 'org.fossify.math',
    [switch]$Gui,
    [ValidateRange(1,10)][int]$Runs = 3
)
$ErrorActionPreference = 'Stop'
$root = (Get-Item -LiteralPath $Runtime).FullName
$cli = Join-Path $root 'WsaCli.exe'
$adb = Join-Path $root 'Platform-Tools\adb.exe'
$status = & $cli /status
$serial = @($status | Where-Object {$_ -match '^serial=127\.0\.0\.1:(15555|58526)$'})
if ($LASTEXITCODE -or $serial.Count -ne 1) { throw 'No running guest.' }
$target = @('-P','15037','-s',$serial[0].Substring(7))
if (Get-ChildItem $root -File -Recurse | Where-Object Extension -in '.ps1','.cmd','.bat','.vbs','.js') {
    throw 'Script in runtime.'
}
$results = foreach ($i in 1..$Runs) {
    $start = [Diagnostics.Stopwatch]::StartNew()
    $launcher = $null
    if ($Gui) {
        $viewerPath = Join-Path $root 'WsaClient.exe'
        $launch = New-Object Diagnostics.ProcessStartInfo
        $launch.FileName=$viewerPath
        $launch.WorkingDirectory=$root
        $launch.Arguments='/launch wsa://'+$Package
        $launch.UseShellExecute=$false
        $viewer=[Diagnostics.Process]::Start($launch)
        $log = $cache = $query = $dispatch = $null
    } else {
        $reply = & $cli /launch "wsa://$Package"
        if ($LASTEXITCODE -or $reply -notmatch '^pid=(\d+) cache=(hit|miss) queryMs=(\d+) dispatchMs=(\d+) log=(.+)$') {
            throw "Launch failed $reply"
        }
        $viewerPath = Join-Path $root 'WsaDirectWindow.exe'
        $viewer = Get-Process -Id ([int]$Matches[1])
        $cache = $Matches[2]
        $query = [int]$Matches[3]
        $dispatch = [int]$Matches[4]
        $log = $Matches[5]
    }
    do {
        $image=$null
        try { $viewer.Refresh(); $image=$viewer.MainModule.FileName }
        catch [System.InvalidOperationException] { if (!$viewer.HasExited) { throw } }
        catch [System.ComponentModel.Win32Exception] { if ($viewer.HasExited) { break } }
        if (!$image) { Start-Sleep -Milliseconds 25 }
    } while (!$image -and !$viewer.HasExited -and $start.ElapsedMilliseconds -lt 2000)
    if ($image -ne $viewerPath) { throw "Wrong viewer process. Expected $viewerPath, observed $image (PID $($viewer.Id))." }
    try {
        $data = ''
        do {
            if ($viewer.HasExited -and (!$Gui -or $launcher)) { throw "Viewer exited. Inspect $log" }
            Start-Sleep -Milliseconds 50
            if (!$log) {
                $log = Get-ChildItem "$env:LOCALAPPDATA\WSA\AppRuns" -Filter "*-$($viewer.Id).log" -ErrorAction SilentlyContinue |
                    Where-Object { $_.CreationTimeUtc -ge $viewer.StartTime.ToUniversalTime().AddSeconds(-1) } |
                    Sort-Object CreationTimeUtc -Descending | Select-Object -First 1 -ExpandProperty FullName
                if (!$log) { continue }
            }
            if (!(Test-Path -LiteralPath $log)) { continue }
            $data = Get-Content -LiteralPath $log -Raw
            if ($Gui -and !$launcher) {
                # The GUI launcher now lives only until the first frame. The
                # independent viewer owns the window throughout the test.
                if ($data -notmatch '(?m)^VIEWER-PID (\d+)') { continue }
                $candidate = Get-Process -Id ([int]$Matches[1])
                if ($candidate.Path -ne (Join-Path $root 'WsaDirectWindow.exe') -or
                    $candidate.StartTime -lt $viewer.StartTime.AddSeconds(-1)) { throw 'Unexpected viewer process.' }
                $launcher = $viewer
                $viewer = $candidate
            }
            if ($data -match '(?m)^CLIENT-TO-FRAME (\d+) ms' -and
                $data -match '(?m)^Status: ok' -and $data -match '(?m)^FIRST-FRAME-OBSERVED \d+ ms native') { break }
        } while ($start.ElapsedMilliseconds -lt 15000)
        $observed = $start.ElapsedMilliseconds
        if ($data -notmatch '(?m)^CLIENT-TO-FRAME (\d+) ms' -or $data -notmatch '(?m)^Status: ok' -or
            $data -notmatch '(?m)^FIRST-FRAME-OBSERVED \d+ ms native') { throw "App or display failed. Inspect $log" }
        if ($Gui -and (!$launcher -or !$launcher.WaitForExit(3000) -or $launcher.ExitCode)) {
            throw "Loading window did not hand off the first frame. Inspect $log"
        }
        $first = [int][regex]::Match($data,'CLIENT-TO-FRAME (\d+) ms').Groups[1].Value
        $display = [regex]::Match($data,'(?m)^READY (\d+) ').Groups[1].Value
        $state = [regex]::Match($data,'(?m)^LaunchState: (\w+)').Groups[1].Value
        $activities = (& $adb @target shell dumpsys activity activities) -join [Environment]::NewLine
        $record = [regex]::Match($activities, "(?ms)^Display #$display \(.*?(?=^Display #|\z)")
        if (!$display -or !$record.Success -or $record.Value -notmatch ('topResumedActivity=[^\r\n]*' + [regex]::Escape($Package) + '/')) {
            throw "No resumed activity on Android display $display."
        }
        [pscustomobject]@{
            App=$Package; Gui=[bool]$Gui; Display=[int]$display; AndroidState=$state; Cache=$cache
            QueryMs=$query; DispatchMs=$dispatch; ClientToObservedFrameMs=$first
            ExternalLaunchToStatusAndFrameMs=$observed; Log=$log
        }
    } finally {
        if (!$viewer.HasExited) {
            $null = $viewer.CloseMainWindow()
            if (!$viewer.WaitForExit(6500)) { throw "Viewer did not close gracefully, pid $($viewer.Id)." }
        }
        $viewer.Dispose()
        if ($launcher) { $launcher.Dispose() }
    }
}
ConvertTo-Json -InputObject @($results) | Set-Content -LiteralPath $OutputPath -Encoding UTF8
$results
