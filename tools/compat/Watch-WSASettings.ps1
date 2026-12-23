# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $AdbPath,
    [Parameter(Mandatory)][ValidateRange(1024,65535)][int] $AdbPort,
    [switch] $Background,
    [switch] $DeveloperBridge,
    [switch] $Vulkan,
    [switch] $Attach
)

$ErrorActionPreference = 'Stop'
$target = "127.0.0.1:$AdbPort"
$driver = if ($Vulkan) { 'PianoGunyahRmProbeGpu' } else { 'PianoGunyahRmProbeLive' }
if ($Vulkan) {
    $guest = @('-P','15037','-s',$target)
    $deadline = (Get-Date).AddSeconds(200)
    $renderer = $null
    $ErrorActionPreference = 'Continue'
    try {
        do {
            if ((& $AdbPath @guest get-state 2>$null) -eq 'device') {
                & $AdbPath @guest shell su 0 setprop debug.hwui.renderer skiavk 2>$null
                $renderer = & $AdbPath @guest shell getprop debug.hwui.renderer 2>$null
                if ($renderer -eq 'skiavk') { break }
            } else {
                $connection = & $AdbPath -P 15037 connect $target 2>$null
                if ($connection -match 'already connected') {
                    & $AdbPath -P 15037 disconnect $target 2>$null | Out-Null
                }
            }
            Start-Sleep -Milliseconds 750
        } while ((Get-Date) -lt $deadline)
    } finally { $ErrorActionPreference = 'Stop' }
    if ($renderer -ne 'skiavk') { throw 'Could not enable Skia Vulkan for Android.' }
    Write-Output 'Android HWUI renderer: skiavk'
}

function Set-GuestRefreshRate120([string[]] $Guest) {
    # Read all startup facts in a single ADB round trip. ADB can be ready
    # before Android's package and display services have started.
    $facts = @(& $AdbPath @Guest shell 'getprop sys.boot_completed; cat /sys/devices/system/cpu/online; getprop ro.boot.ddr_size; head -n 1 /proc/meminfo; cmd display get-active-mode 0' 2>$null)
    if ($facts.Count -lt 4 -or $facts[0] -ne '1') {
        return $false
    }
    $script:bootReady = $true
    if (!$script:hardwareReported) {
        $online = $facts[1]
        $ram = $facts[2]
        $mem = $facts[3]
        if ($online -and $ram -and $mem) {
            Write-Host ("{0:o} Android online CPUs {1}, DDR {2}, {3}" -f (Get-Date),$online,$ram,$mem)
            $script:hardwareReported = $true
        }
    }
    $ratePattern = 'Refresh Rate:\s*120(?:\.0+)?\s+Hz\s*$'
    $active = $facts | Select-Object -Skip 4
    if ($active -match $ratePattern) { return $true }
    $modes = & $AdbPath @Guest shell cmd display get-supported-modes 0 2>$null
    $width = $null
    $height = $null
    foreach ($line in $modes) {
        $match = [regex]::Match($line, ('Resolution:\s*(\d+)x(\d+),\s*' + $ratePattern))
        if ($match.Success) {
            $width = [int]$match.Groups[1].Value
            $height = [int]$match.Groups[2].Value
            break
        }
    }
    if (!$width) {
        return $false
    }
    & $AdbPath @Guest shell cmd display set-user-preferred-display-mode $width $height 120 0 false 2>$null | Out-Null
    if ($LASTEXITCODE) {
        return $false
    }
    $active = & $AdbPath @Guest shell cmd display get-active-mode 0 2>$null
    return [bool]($active -match $ratePattern)
}

$package = & (Join-Path $PSScriptRoot 'Get-WSASettingsPackage.ps1')
if (!$package) { return }
$preferences = [Windows.Management.Core.ApplicationDataManager, Windows.Management.Core, ContentType=WindowsRuntime]::CreateForPackageFamily(
    $package.PackageFamilyName)
$scrcpy = Join-Path $PSScriptRoot 'WindowBridge\scrcpy.exe'
$directWindow = Join-Path $PSScriptRoot 'DirectWindow\WsaDirectWindow.exe'
$packagedWindows = @('WsaClient.exe','WsaDirectWindow.exe') | ForEach-Object {
    if ($package.InstallLocation) { Join-Path $package.InstallLocation "WsaClient\$_" }
}
$adbBridge = Join-Path $PSScriptRoot 'WsaAdbBridge.exe'
$syncApps = Join-Path $PSScriptRoot 'Sync-WSASettingsApps.ps1'
$legacy = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$canSyncApps = (Test-Path -LiteralPath $syncApps -PathType Leaf) -and
    (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'WsaLink.exe') -PathType Leaf)

$idle = [Diagnostics.Stopwatch]::StartNew()
$previousMode = $null
$developerProcess = $null
$developerEnabled = $false
$nextCatalogCheck = [DateTime]::MinValue
$publishedPackages = $null
$pendingPackages = $null
$catalogSync = $null
$stopReason = $null
$nextRefreshCheck = [DateTime]::MinValue
$script:bootReady = !$Vulkan
try {
    while (!$stopReason) {
        if ($Attach -and (Get-Service -Name $driver -ErrorAction SilentlyContinue).Status -ne 'Running') { return }
        $values = $preferences.LocalSettings.Values
        if ($Vulkan -and (Get-Date) -ge $nextRefreshCheck) {
            $ErrorActionPreference = 'Continue'
            try { $refreshReady = Set-GuestRefreshRate120 $guest }
            finally { $ErrorActionPreference = 'Stop' }
            $nextRefreshCheck = if ($refreshReady) { [DateTime]::MaxValue }
                elseif (!$script:bootReady) { (Get-Date).AddMilliseconds(600) }
                else { (Get-Date).AddSeconds(15) }
            if ($refreshReady) { Write-Output ("{0:o} Android primary display active at 120 Hz" -f (Get-Date)) }
        }
        $developerRequested = $values['DeveloperModeEnabled'] -eq $true
        if ($DeveloperBridge -and $developerRequested -ne $developerEnabled -and $AdbPort -ne 58526) {
            $developerEnabled = $developerRequested
            if ($developerEnabled) {
                $arguments = @('58526',$PID)
                if ($Vulkan) { $arguments += '--gpu-probe' }
                $developerProcess = Start-Process -FilePath $adbBridge -ArgumentList $arguments -WindowStyle Hidden -PassThru
                if ($developerProcess.WaitForExit(250)) {
                    Write-Warning 'Could not listen for WSA developer ADB connections on 127.0.0.1:58526.'
                } else {
                    Write-Output ("{0:o} SettingsApp Developer mode enabled on 127.0.0.1:58526" -f (Get-Date))
                }
            } elseif ($developerProcess -and !$developerProcess.HasExited) {
                $developerProcess.Kill()
                Write-Output ("{0:o} SettingsApp Developer mode disabled" -f (Get-Date))
            }
        }
        if ($Background) {
            $mode = $values['VMLifeCycleMode']
            $hasAppWindow = Get-Process -Name scrcpy,WsaDirectWindow,WsaClient -ErrorAction SilentlyContinue |
                Where-Object { $_.Path -in @($scrcpy,$directWindow) -or
                    ($_.MainWindowHandle -ne [IntPtr]::Zero -and $_.Path -in $packagedWindows) } | Select-Object -First 1
            if ($mode -ne $previousMode -or $hasAppWindow) { $idle.Restart() }
            $previousMode = $mode
            if ($mode -eq 1 -and $idle.Elapsed.TotalMinutes -ge 10) { $stopReason = 'SettingsApp As needed idle timeout' }
        }
        if ($canSyncApps -and $catalogSync -and $catalogSync.HasExited) {
                if ($catalogSync.ExitCode -eq 0) {
                    $publishedPackages = $pendingPackages
                    Write-Output ("{0:o} Updated the original SettingsApp application catalog." -f (Get-Date))
                }
                $catalogSync.Dispose()
                $catalogSync = $null
        }
        if ($canSyncApps -and $script:bootReady -and (Get-Date) -ge $nextCatalogCheck) {
            $nextCatalogCheck = (Get-Date).AddSeconds(15)
            if (!$catalogSync) {
                $devices = & $AdbPath -P 15037 devices
                $selectedPort = $AdbPort
                if (!($devices -match ('^{0}\s+device$' -f [regex]::Escape($target))) -and
                    $developerProcess -and !$developerProcess.HasExited -and $devices -match '^127\.0\.0\.1:58526\s+device$') {
                    $selectedPort = 58526
                }
                $guestAddress = "127.0.0.1:$selectedPort"
                if ($devices -match ('^{0}\s+device$' -f [regex]::Escape($guestAddress))) {
                    $ErrorActionPreference = 'Continue'
                    try {
                        $querySucceeded = $false
                        if ($Vulkan -or (& $AdbPath -P 15037 -s $guestAddress shell getprop sys.boot_completed 2>$null) -eq '1') {
                            $installed = & $AdbPath -P 15037 -s $guestAddress shell cmd package list packages -3 --show-versioncode 2>$null
                            $querySucceeded = $LASTEXITCODE -eq 0
                        }
                    } finally { $ErrorActionPreference = 'Stop' }
                    $signature = ($installed | Sort-Object) -join "`n"
                    if ($querySucceeded -and $signature -ne $publishedPackages) {
                        $pendingPackages = $signature
                        $catalogSync = Start-Process -FilePath $legacy -WindowStyle Hidden -PassThru -ArgumentList @(
                            '-NoProfile','-ExecutionPolicy','Bypass','-File', ('"{0}"' -f $syncApps), '-AdbPort',$selectedPort)
                    }
                }
            }
        }
        Start-Sleep -Milliseconds 750
    }

    Write-Output ("{0:o} {1}" -f (Get-Date),$stopReason)
    $ports = @($AdbPort)
    if ($developerProcess -and !$developerProcess.HasExited -and $AdbPort -ne 58526) { $ports += 58526 }
    & (Join-Path $PSScriptRoot 'Stop-WSAGuest.ps1') -AdbPath $AdbPath -AdbPort $ports -Driver $driver
} finally {
    if ($catalogSync) { $catalogSync.Dispose() }
    if ($developerProcess -and !$developerProcess.HasExited) { $developerProcess.Kill() }
}
