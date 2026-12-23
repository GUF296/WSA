# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [ValidateRange(1024,65535)][int] $AdbPort = 15555,
    [string] $InputCatalog,
    [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
$pkg = & (Join-Path $PSScriptRoot 'Get-WSASettingsPackage.ps1')
if (!$pkg) { throw 'A supported WSA Settings package is unavailable.' }
$family = $pkg.PackageFamilyName
$launcher = Join-Path $PSScriptRoot 'WsaLink.exe'
$iconDir = Join-Path $env:LOCALAPPDATA "Packages\$family\LocalState\GunyahAppIcons"
# The original Settings Broker recognizes its Android records by this substring in ModifyPath.
# Place the real launcher here so the record remains usable and the Broker can stay unmodified.
$linkDir = Join-Path $iconDir 'MicrosoftCorporationII.WindowsSubsystemForAndroid'
$linkPath = Join-Path $linkDir 'WsaLink.exe'
$packagePattern = '^[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+$'
$uninstallKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall'

if ($InputCatalog) {
    $installed = @{}
    $added = 0
    try {
        $catalog = Get-Content -LiteralPath $InputCatalog -Raw | ConvertFrom-Json
        if (!$catalog.Validated) { throw 'Invalid Android apps catalog.' }
        if (!(Test-Path -LiteralPath $uninstallKey)) { New-Item -Path $uninstallKey -Force | Out-Null }
        foreach ($app in $catalog.Apps) {
            if ($app.PackageName -notmatch $packagePattern -or [string]::IsNullOrWhiteSpace($app.Title)) { continue }
            $packageName = $app.PackageName
            $installed[$packageName] = $true
            $key = Join-Path $uninstallKey $packageName
            $record = $null
            if (Test-Path -LiteralPath $key) {
                $record = Get-ItemProperty -LiteralPath $key
                if ($record.GunyahWsaManaged -ne 1 -and $record.GunyahSettingsTest -ne 1) { continue }
            } else {
                New-Item -Path $key | Out-Null
            }
            $fields = @{
                AndroidPackageName = $packageName
                DisplayName = [string]$app.Title
                DisplayVersion = [string]$app.Version
                AndroidInstallSource = [string]$app.InstallSource
                ModifyPath = ('"{0}" /open "wsa-client://app-settings/?package={1}"' -f
                    $linkPath,$packageName)
            }
            $icon = Join-Path $iconDir "$packageName.ico"
            if (Test-Path -LiteralPath $icon -PathType Leaf) { $fields.DisplayIcon = $icon }
            foreach ($entry in $fields.GetEnumerator()) {
                New-ItemProperty -LiteralPath $key -Name $entry.Key -Value $entry.Value -PropertyType String -Force | Out-Null
            }
            New-ItemProperty -LiteralPath $key -Name GunyahWsaManaged -Value 1 -PropertyType DWord -Force | Out-Null
            ++$added
        }
        foreach ($entry in (Get-ChildItem -LiteralPath $uninstallKey)) {
            $key = Join-Path $uninstallKey $entry.PSChildName
            if ($entry.PSChildName -match $packagePattern -and !$installed.ContainsKey($entry.PSChildName) -and
                (Get-ItemProperty -LiteralPath $key).GunyahWsaManaged -eq 1) {
                Remove-Item -LiteralPath $key
            }
        }
        @{ Updated = $added } | ConvertTo-Json -Compress | Set-Content -LiteralPath $ResultPath -Encoding UTF8
    } catch {
        @{ Error = $_.Exception.Message } | ConvertTo-Json -Compress | Set-Content -LiteralPath $ResultPath -Encoding UTF8
        throw
    }
    return
}

if (!(Test-Path -LiteralPath $launcher -PathType Leaf)) { throw 'The Gunyah WSA link launcher is unavailable.' }
$adb = Join-Path $PSScriptRoot 'Platform-Tools\adb.exe'
$serial = "127.0.0.1:$AdbPort"
$guest = @('-P','15037','-s',$serial)
$apps = @(& (Join-Path $PSScriptRoot 'Get-WSAGuestApps.ps1') -AdbPort $AdbPort -IncludeNonLaunchable)
$publishedCatalog = Join-Path $PSScriptRoot 'AppRuns\SettingsApps.json'
$knownTitles = @{}
if (Test-Path -LiteralPath $publishedCatalog -PathType Leaf) {
    $published = Get-Content -LiteralPath $publishedCatalog -Raw | ConvertFrom-Json
    foreach ($app in $published.Apps) {
        if ($app.PackageName -match $packagePattern -and $app.Title) { $knownTitles[$app.PackageName] = $app.Title }
    }
}
$sources = & $adb @guest shell cmd package list packages -3 -i
if ($LASTEXITCODE) { throw 'The guest stopped before the apps catalog was complete.' }
New-Item -Path $linkDir -ItemType Directory -Force | Out-Null
Copy-Item -LiteralPath $launcher -Destination $linkPath
function Export-IconPng([string] $Icon, [string] $Png) {
    $bytes = [IO.File]::ReadAllBytes($Icon)
    if ($bytes.Length -lt 22 -or [BitConverter]::ToUInt32($bytes,0) -ne 65536) { return }
    $frames = [BitConverter]::ToUInt16($bytes,4)
    $bestSize = 0
    $bestFrame = $null
    for ($index = 0; $index -lt $frames -and (22 + 16 * $index) -le $bytes.Length; ++$index) {
        $offset = 6 + 16 * $index
        $frameBytes = [BitConverter]::ToUInt32($bytes,$offset + 8)
        $frameAt = [BitConverter]::ToUInt32($bytes,$offset + 12)
        if ($frameBytes -lt 24 -or ([long]$frameAt + $frameBytes) -gt $bytes.Length -or
            [BitConverter]::ToUInt64($bytes,$frameAt) -ne 0x0a1a0a0d474e5089) { continue }
        $width = if ($bytes[$offset]) { [int]$bytes[$offset] } else { 256 }
        $height = if ($bytes[$offset+1]) { [int]$bytes[$offset+1] } else { 256 }
        if ($width * $height -gt $bestSize) {
            $bestSize = $width * $height
            $bestFrame = New-Object byte[] $frameBytes
            [Array]::Copy($bytes,[int]$frameAt,$bestFrame,0,[int]$frameBytes)
        }
    }
    if ($bestFrame) { [IO.File]::WriteAllBytes($Png,$bestFrame) }
}
$entries = foreach ($app in $apps) {
    $packageName = $app.PackageName
    $info = & $adb @guest shell dumpsys package $packageName
    if ($LASTEXITCODE) { throw 'The guest stopped while reading application metadata.' }
    $foundVersion = $info | Select-String '^\s+versionName=(.+)$' | Select-Object -First 1
    $foundSource = $sources | Select-String ('^package:' + [regex]::Escape($packageName) + '\s+installer=(.+)$') |
        Select-Object -First 1
    $version = if ($foundVersion) { $foundVersion.Matches[0].Groups[1].Value }
    $installSource = if ($foundSource) { $foundSource.Matches[0].Groups[1].Value }
    if ($installSource -in @('null','com.android.shell')) { $installSource = '' }
    $icon = Join-Path $PSScriptRoot "AppIcons\$packageName.ico"
    if (Test-Path -LiteralPath $icon -PathType Leaf) {
        Export-IconPng $icon (Join-Path $iconDir "$packageName.png")
        Copy-Item -LiteralPath $icon -Destination (Join-Path $iconDir "$packageName.ico")
    }
    $title = if ($app.Title -eq $packageName -and $knownTitles.ContainsKey($packageName)) {
        $knownTitles[$packageName]
    } else {
        $app.Title
    }
    [pscustomobject]@{ PackageName = $packageName; Title = $title; Version = $version; InstallSource = $installSource }
}
$work = Join-Path $PSScriptRoot ('AppRuns\Registry-' + [guid]::NewGuid().ToString('N'))
New-Item -Path $work -ItemType Directory -Force | Out-Null
$catalogPath = Join-Path $work 'InstalledApps.json'
$replyPath = Join-Path $work 'RegistryResult.json'
@{ Validated = $true; Apps = @($entries) } | ConvertTo-Json | Set-Content -LiteralPath $catalogPath -Encoding UTF8
$legacy = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$flags = ('-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File "{0}" -InputCatalog "{1}" -ResultPath "{2}"' -f
    $PSCommandPath,$catalogPath,$replyPath)
Invoke-CommandInDesktopPackage -PackageFamilyName $family -AppId App -Command $legacy -Args $flags -PreventBreakaway
$deadline = (Get-Date).AddSeconds(15)
do {
    if (Test-Path -LiteralPath $replyPath -PathType Leaf) {
        $result = Get-Content -LiteralPath $replyPath -Raw | ConvertFrom-Json
        if ($result.Error) { throw $result.Error }
        Copy-Item -LiteralPath $catalogPath -Destination $publishedCatalog
        Write-Output ("Published {0} guest apps to the original SettingsApp catalog." -f $result.Updated)
        return
    }
    Start-Sleep -Milliseconds 250
} while ((Get-Date) -lt $deadline)
throw 'The original WSA package did not complete its apps catalog update.'
