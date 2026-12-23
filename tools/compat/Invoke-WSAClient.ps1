# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('Settings','Open','Start','Status','Plan','Apps','PublishApps','ForceStop','Stop')]
    [string] $Action,
    [string] $Argument
)

$ErrorActionPreference = 'Stop'
if ($Action -eq 'Settings') {
    $package = & (Join-Path $PSScriptRoot 'Get-WSASettingsPackage.ps1') -PreferRepack
    if (!$package) { throw 'A supported WSA Settings package is required.' }
    Start-Process -FilePath (Join-Path $env:WINDIR 'explorer.exe') -ArgumentList (
        "shell:AppsFolder\$($package.PackageFamilyName)!SettingsApp")
    return
}

$marker = Join-Path ([Environment]::GetFolderPath('UserProfile')) '.wsa-gunyah\Runtime.txt'
$runtime = (Get-Content -LiteralPath $marker -Raw).Trim()
if (!$runtime -or ![IO.Path]::IsPathRooted($runtime)) { throw 'Set the Gunyah runtime directory in .wsa-gunyah\Runtime.txt.' }
$runtime = (Get-Item -LiteralPath $runtime).FullName
$start = Join-Path $runtime 'Start-WSA.ps1'
$adb = Join-Path $runtime 'Platform-Tools\adb.exe'
if (!(Test-Path -LiteralPath $start -PathType Leaf) -or !(Test-Path -LiteralPath $adb -PathType Leaf)) {
    throw 'The configured Gunyah runtime is incomplete.'
}

if ($Action -eq 'Plan') {
    & $start -ShowPlan | ConvertTo-Json -Depth 3
    return
}

$service = foreach ($driver in 'PianoGunyahRmProbeLive','PianoGunyahRmProbeGpu') {
    $candidate = Get-Service -Name $driver -ErrorAction SilentlyContinue
    if ($candidate.Status -eq 'Running') { $candidate; break }
}
$running = [bool]$service

function Get-GuestPort {
    $ports = 15555,58526
    $paths = @(Join-Path $runtime 'WsaAdbBridge.exe') + @(
        Join-Path $runtime 'Runtime-Smp\WsaAdbBridge.exe'
        Join-Path $runtime 'Runtime-LargeDMA\WsaAdbBridge.exe'
        Join-Path $runtime 'Runtime-Vulkan\WsaAdbBridge.exe'
    )
    $listeners = Get-NetTCPConnection -LocalAddress 127.0.0.1 -LocalPort $ports -State Listen -ErrorAction SilentlyContinue |
        Where-Object {
            $owner = Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue
            $owner.ProcessName -eq 'WsaAdbBridge' -and (!$owner.Path -or $owner.Path -in $paths)
        }
    $devices = & $adb -P 15037 devices
    if ($LASTEXITCODE) { throw 'The Gunyah Android ADB server did not respond.' }
    foreach ($port in $ports) {
        if ($listeners.LocalPort -contains $port -and $devices -match "^127\.0\.0\.1:$port\s+device$") {
            return $port
        }
    }
}

if ($Action -eq 'Start' -or ($Action -eq 'Open' -and $Argument -match '^wsa://system/?$')) {
    if (!$running) { & $start -Background }
    return
}
if ($Action -eq 'Open') {
    & (Join-Path $runtime 'Open-WSAUri.ps1') -Uri $Argument
    return
}

if ($Action -eq 'Stop') {
    if ($running) {
        & (Join-Path $runtime 'Stop-WSAGuest.ps1') -AdbPath $adb -AdbPort 15555,58526 -Driver $service.Name
    }
    return
}

$port = if ($running) { Get-GuestPort }
if ($Action -eq 'Status') {
    $booted = $false
    if ($port) {
        $booted = (& $adb -P 15037 -s "127.0.0.1:$port" shell getprop sys.boot_completed) -eq '1'
    }
    [pscustomobject]@{ Driver = [string]$service.Status; AdbPort = $port; GuestBooted = $booted } | ConvertTo-Json
    return
}
if (!$port) { throw 'The Gunyah Android guest is not connected.' }

$guest = @('-P','15037','-s',"127.0.0.1:$port")
switch ($Action) {
    'Apps' {
        $apps = @(& (Join-Path $runtime 'Get-WSAGuestApps.ps1') -AdbPort $port)
        ConvertTo-Json -InputObject $apps
    }
    'PublishApps' {
        & (Join-Path $runtime 'Sync-WSASettingsApps.ps1') -AdbPort $port
    }
    'ForceStop' {
        if ($Argument -notmatch '^[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+$') {
            throw 'Specify a third-party Android package name.'
        }
        $packages = & $adb @guest shell cmd package list packages -3
        if ($LASTEXITCODE -or $packages -notcontains "package:$Argument") {
            throw 'The app is not installed as a third-party package in the Gunyah guest.'
        }
        & $adb @guest shell am force-stop $Argument
        if ($LASTEXITCODE) { throw 'Android could not force-stop the app.' }
    }
}
