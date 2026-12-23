# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [ValidateRange(1024,65535)][int] $AdbPort = 15555,
    [switch] $IncludeNonLaunchable
)

$ErrorActionPreference = 'Stop'
$adb = Join-Path $PSScriptRoot 'Platform-Tools\adb.exe'
$scrcpy = Join-Path $PSScriptRoot 'WindowBridge\scrcpy.exe'
$serial = "127.0.0.1:$AdbPort"
$env:ADB = $adb
$env:ADB_SERVER_SOCKET = 'tcp:127.0.0.1:15037'
$guest = @('-P', '15037', '-s', $serial)
$old = $ErrorActionPreference
try {
    $ErrorActionPreference = 'Continue'
    $packages = & $adb @guest shell cmd package list packages -3 2>$null
    if ($LASTEXITCODE) { throw 'The local Android guest is unavailable.' }
    $list = & $scrcpy --serial $serial --list-apps 2>$null
    if ($LASTEXITCODE) { throw 'Could not read the list of launchable Android apps.' }
} finally {
    $ErrorActionPreference = $old
}
$named = @{}
foreach ($entry in $list) {
    if ($entry -notmatch '^\s*-\s+(?<name>.+?)\s{2,}(?<package>[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)\s*$') {
        continue
    }
    $packageName = $Matches.package
    if ($packages -notcontains "package:$packageName") { continue }
    $title = ($Matches.name.Trim() -replace '[\x00-\x1f"]', '').Trim()
    if (!$title -or $title.Length -gt 100) { $title = $packageName }
    $named[$packageName] = $true
    [pscustomobject]@{ PackageName = $packageName; Title = $title }
}
if ($IncludeNonLaunchable) {
    foreach ($entry in $packages) {
        if ($entry -match '^package:(?<name>[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)$') {
            $packageName = $Matches.name
            if (!$named.ContainsKey($packageName)) {
                [pscustomobject]@{ PackageName = $packageName; Title = $packageName }
            }
        }
    }
}
