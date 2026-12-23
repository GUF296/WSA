# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [string] $DesktopDirectory = [Environment]::GetFolderPath('DesktopDirectory'),
    [ValidateRange(1024,65535)][int] $AdbPort = 15555,
    [switch] $UpdateExisting
)

$ErrorActionPreference = 'Stop'
$client = Join-Path $env:LOCALAPPDATA 'Microsoft\WindowsApps\WsaClient.exe'
if (!(Test-Path -LiteralPath $client -PathType Leaf)) { throw 'Install the WSA package with its WsaClient execution alias first.' }
$launch = Join-Path $PSScriptRoot 'Open-WSAApp.ps1'
$legacy = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$shell = New-Object -ComObject WScript.Shell
if ($UpdateExisting) {
    $catalog = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'AppRuns\SettingsApps.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($catalog.Validated -ne $true) { throw 'No verified Android app catalog.' }
    $entries = $catalog.Apps
} else {
    $entries = & (Join-Path $PSScriptRoot 'Get-WSAGuestApps.ps1') -AdbPort $AdbPort
}
foreach ($entry in $entries) {
    $packageName = $entry.PackageName
    $title = $entry.Title
    if ($packageName -notmatch '\A[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+\z' -or
        [string]::IsNullOrWhiteSpace($title) -or $title.Length -gt 100 -or $title -match '[\x00-\x1f"]') { continue }
    $name = ($title -replace '[<>:"/\\|?*]', '_') + ' (Android).lnk'
    $path = Join-Path $DesktopDirectory $name
    $exists = Test-Path -LiteralPath $path -PathType Leaf
    if ($UpdateExisting -and !$exists) { continue }
    $oldArguments = '-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File "{0}" -Package {1} -Title "{2}"' -f $launch,$packageName,$title
    $arguments = '/launch wsa://' + $packageName
    $shortcut = $shell.CreateShortcut($path)
    if ($exists -and !(
        ($shortcut.TargetPath -eq $legacy -and $shortcut.Arguments -eq $oldArguments) -or
        ($shortcut.TargetPath -eq $client -and $shortcut.Arguments -eq $arguments))) {
        Write-Warning "Existing desktop shortcut kept: $path"
        continue
    }
    $shortcut.TargetPath = $client
    $shortcut.Arguments = $arguments
    $shortcut.WorkingDirectory = $PSScriptRoot
    $shortcut.Description = $title
    $icon = Join-Path $PSScriptRoot "AppIcons\$packageName.ico"
    $shortcut.IconLocation = if (Test-Path -LiteralPath $icon -PathType Leaf) { "$icon,0" } else { "$client,0" }
    $shortcut.Save()
    Get-Item -LiteralPath $path
}
