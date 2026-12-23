# SPDX-License-Identifier: BSD-2-Clause-Patent
# Only for an isolated renderer built with the synthetic producer included.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$TestRenderer,
    [Parameter(Mandatory)][string]$ProbeAssembly,
    [Parameter(Mandatory)][string]$DesktopSampler,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidatePattern('^\d+x\d+(?::\d+x\d+)?$')][string]$Size='4096x4096:1664x1664',
    [ValidateRange(2,30)][int]$Seconds=5,
    [switch]$Optimal,
    [switch]$Deferred,
    [switch]$Copy
)
$ErrorActionPreference='Stop'
if ($Deferred -and $Copy) { throw 'Choose either deferred direct presentation or the copy control.' }
if ($Deferred) { $Optimal=$true }
$dest = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $dest -Force | Out-Null
$config = [ordered]@{
    Renderer=(Get-Item -LiteralPath $TestRenderer).FullName
    Assembly=(Get-Item -LiteralPath $ProbeAssembly).FullName
    Size=$Size; Count=($Seconds+3)*125; Optimal=[bool]$Optimal; Deferred=[bool]$Deferred; Copy=[bool]$Copy
}
$config | ConvertTo-Json | Set-Content -LiteralPath "$dest\window.json" -Encoding UTF8
$child = {
    $ErrorActionPreference='Stop'
    $c=Get-Content "$PSScriptRoot\window.json" -Raw | ConvertFrom-Json
    $env:VK_LOADER_DEBUG='error'
    $env:WSA_TEST_VISIBLE='1'
    $env:WSA_TEST_OPTIMAL=if($c.Optimal){'1'}else{'0'}
    $env:WSA_TEST_LAZY=if($c.Deferred){'1'}else{'0'}
    $env:GFXSTREAM_GUNYAH_OPTIMAL_WINDOW=$env:WSA_TEST_LAZY
    $env:GFXSTREAM_GUNYAH_REUSE_WINDOW=$env:WSA_TEST_LAZY
    $env:GFXSTREAM_GUNYAH_LINEAR_COLORBUFFER='1'
    $env:GFXSTREAM_GUNYAH_PRODUCER_WINDOW=if($c.Copy){'0'}else{'1'}
    [void][Reflection.Assembly]::LoadFrom($c.Assembly)
    exit [WsaGraphicsProbe]::Main([string[]]@($c.Renderer,$c.Count,$c.Size))
}
$child.ToString() | Set-Content -LiteralPath "$dest\window.ps1" -Encoding UTF8
$ps = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$p = Start-Process -FilePath $ps -ArgumentList @('-NoProfile','-STA','-ExecutionPolicy','Bypass','-File',('"{0}\window.ps1"' -f $dest)) -WindowStyle Hidden -PassThru -RedirectStandardOutput "$dest\present.txt" -RedirectStandardError "$dest\renderer.log"
try {
    $deadline=[DateTime]::UtcNow.AddSeconds(25)
    do {
        Start-Sleep -Milliseconds 100
        if($p.HasExited -or [DateTime]::UtcNow -gt $deadline){throw "No test window. See $dest\renderer.log"}
        $line=[string](Get-Content "$dest\present.txt" -Tail 1 -ErrorAction SilentlyContinue)
    } until($line -match 'HWND=([A-F0-9]+)')
    $handleHex=$Matches[1]
    Start-Sleep -Milliseconds 550
    $sampler=Start-Process -FilePath $DesktopSampler -ArgumentList @($handleHex,$Seconds) -WindowStyle Hidden -Wait -PassThru -RedirectStandardOutput "$dest\desktop.csv" -RedirectStandardError "$dest\desktop.err"
    if($sampler.ExitCode){throw (Get-Content "$dest\desktop.err" -Raw)}
    if(!$p.WaitForExit(60000) -or $p.ExitCode){throw "Test failed. See $dest\renderer.log"}
    $stats = Get-Content "$dest\renderer.log" -Raw
    if($stats -notmatch 'WSA probe complete' -or $stats -notmatch 'padded rows and retirement verified' -or
       $stats -match 'producer present failed|VK_TIMEOUT|VK_ERROR_DEVICE_LOST' -or
       (!$Copy -and $stats -notmatch 'WSA producer present') -or
       ($Copy -and $stats -match 'WSA producer present')){ throw 'Unexpected test renderer path.' }
    if($Deferred -and ($stats -notmatch 'source=optimal' -or $stats -notmatch 'retirement verified .* lazy=1' -or
        $stats -notmatch 'deferred materializations=\d+')) { throw 'The deferred optimal path was not exercised.' }
    $rows=@(Import-Csv -LiteralPath "$dest\desktop.csv")
    if($rows.Count -lt 2 -or ($rows[0].PSObject.Properties['visible'] -and ($rows | Where-Object visible -ne '1'))){throw 'No unobscured desktop measurement.'}
    $elapsed=[double]$rows[-1].seconds - [double]$rows[0].seconds
    $changes=($rows | Select-Object -Skip 1 | Measure-Object changed -Sum).Sum
    $line=Get-Content "$dest\present.txt" | Where-Object { $_ -match 'post/s=' } | Select-Object -First 1
    if($line -notmatch 'post/s=([\d.]+)'){throw 'Missing presentation count.'}
    $result=[pscustomobject]@{Size=$Size; Optimal=[bool]$Optimal; Deferred=[bool]$Deferred; Copy=[bool]$Copy; PostsPerSecond=[double]$Matches[1]
        ChangesPerSecond=[Math]::Round($changes/$elapsed,2); Seconds=[Math]::Round($elapsed,3)
        Changes=$changes; Samples=$rows.Count; Accumulated=($rows | Measure-Object accumulated -Sum).Sum}
    $result | ConvertTo-Json | Set-Content -LiteralPath "$dest\desktop.json" -Encoding UTF8
    $result
} finally {
    if(!$p.HasExited -and !$p.WaitForExit(20000)){ $p.Kill() }
    $p.Dispose()
}
