# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+$')][string] $Package,
    [Parameter(Mandatory)][ValidatePattern('^[^\x00-\x1f"]{1,100}$')][string] $Title,
    [switch] $SystemFiles,
    [switch] $TestNativeReader,
    [ValidateSet('Developer','Privacy','Legal','AppDetails')][string] $SettingsPage
)

$ErrorActionPreference = 'Stop'
if ($SystemFiles -and $Package -ne 'com.android.documentsui') {
    throw 'The system Files action only opens the Android file manager.'
}
$androidSettings = $SettingsPage -and $SettingsPage -ne 'AppDetails'
if ($androidSettings -and $Package -ne 'com.android.settings') {
    throw 'The system settings action requires the Android settings package.'
}
$adb = Join-Path $PSScriptRoot 'Platform-Tools\adb.exe'
$scrcpy = Join-Path $PSScriptRoot 'WindowBridge\scrcpy.exe'
$start = Join-Path $PSScriptRoot 'Start-WSA.ps1'
foreach ($file in $adb, $scrcpy, $start) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing WSA runtime file $file." }
}
$serial = '127.0.0.1:15555'
$developerListener = Get-NetTCPConnection -LocalAddress 127.0.0.1 -LocalPort 58526 -State Listen -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($developerListener -and (Get-Process -Id $developerListener.OwningProcess -ErrorAction SilentlyContinue).Name -eq 'WsaAdbBridge') {
    $devices = & $adb -P 15037 devices
    if (!($devices -match '^127\.0\.0\.1:15555\s+device$')) { $serial = '127.0.0.1:58526' }
}
$guest = @('-P', '15037', '-s', $serial)
$vulkan = Test-Path -LiteralPath (Join-Path $PSScriptRoot 'WSA.vulkan.disk') -PathType Leaf
$directConfig = Join-Path $PSScriptRoot 'WSA.vulkan.direct'
$direct = $vulkan -and !$SettingsPage -and !$SystemFiles -and
    (Test-Path -LiteralPath $directConfig -PathType Leaf) -and
    ((Get-Content -LiteralPath $directConfig) -contains $Package)
$directRoot = Join-Path $PSScriptRoot 'DirectWindow'
$directViewer = Join-Path $directRoot 'WsaDirectWindow.exe'
if ($TestNativeReader) {
    $latest = Get-ChildItem (Join-Path $PSScriptRoot 'Runs') -Directory |
        Sort-Object Name -Descending | Select-Object -First 1
    $testDisk = 'Validation\VirtIO3D\Android-21\Android-test.raw'
    $profiles = Join-Path $PSScriptRoot 'Validation\Dma-Swiotlb\Boot\Profiles-Display'
    $live = if ($latest) { Get-Content -LiteralPath (Join-Path $latest.FullName 'Resources.json') -Raw | ConvertFrom-Json }
    if (!$direct -or !$live -or $live.DmaPoolMiB -ne 384 -or
        !$live.BootPackets -or (Split-Path -Parent $live.BootPackets[0]) -ne $profiles -or
        ($live.Disk -and $live.Disk -ne (Join-Path $PSScriptRoot $testDisk)) -or
        (!$live.Disk -and (Get-Content -LiteralPath (Join-Path $PSScriptRoot 'WSA.vulkan.disk') -Raw).Trim() -ne $testDisk) -or
        (& $adb @guest shell getprop sys.boot_completed) -ne '1') {
        throw 'The native reader test requires a running Android-test.raw guest and a direct application.'
    }
    $directRoot = Join-Path $PSScriptRoot 'Validation\Dma-Swiotlb\Native'
}

function GuestReady {
    $previous = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        return ((& $adb @guest get-state 2>$null) -eq 'device')
    } finally {
        $ErrorActionPreference = $previous
    }
}

function BridgeListening {
    $probe = [Net.Sockets.TcpClient]::new()
    try {
        $pending = $probe.ConnectAsync('127.0.0.1', [int]($serial.Split(':')[1]))
        return ($pending.Wait(300) -and $probe.Connected)
    } catch {
        return $false
    } finally {
        $probe.Dispose()
    }
}

$logs = Join-Path $PSScriptRoot 'AppRuns'
New-Item -ItemType Directory -Path $logs -Force | Out-Null
$lockPath = Join-Path $logs 'Launch.lock'
$launchLock = $null
$bootRequestedAt = $null
$failureMarker = $null
try {
    $lockDeadline = (Get-Date).AddSeconds(225)
    do {
        try {
            $launchLock = [IO.File]::Open($lockPath,[IO.FileMode]::OpenOrCreate,[IO.FileAccess]::ReadWrite,[IO.FileShare]::None)
        } catch [IO.IOException] {
            if (($_.Exception.HResult -band 65535) -notin @(32,33)) { throw }
            Start-Sleep -Milliseconds 250
        }
    } while (!$launchLock -and (Get-Date) -lt $lockDeadline)
    if (!$launchLock) { throw 'The Android startup is still in progress.' }
    $windowTitle = if ($SettingsPage) { 'Android Settings' } else { $Title }
    $viewer = if ($direct) { $directViewer } else { $scrcpy }
    $existing = Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($viewer)) -ErrorAction SilentlyContinue | Where-Object {
        $_.Path -eq $viewer -and $_.MainWindowTitle -eq $windowTitle
    } | Select-Object -First 1
    if ($existing -and !$SettingsPage) {
        $processStopped = !(GuestReady)
        if (!$SystemFiles -and !$processStopped) {
            $packageState = & $adb @guest shell dumpsys package $Package
            $processStopped = $LASTEXITCODE -eq 0 -and $packageState -match '^\s*User 0: .*\bstopped=true\b'
        }
        if (!$processStopped) {
            (New-Object -ComObject WScript.Shell).AppActivate($existing.Id) | Out-Null
            return
        }
        $existing.CloseMainWindow() | Out-Null
        if (!$existing.WaitForExit(2500)) {
            throw "The previous Android window for $Package did not close."
        }
    }
    if (!(GuestReady) -and !(BridgeListening)) {
        if ($TestNativeReader) { throw 'The display test guest disconnected. No automatic launch was attempted.' }
        $bootRequestedAt = [DateTime]::UtcNow
        $requestId = [guid]::NewGuid()
        $failureMarker = Join-Path $logs ($requestId.ToString('N') + '.failed')
        & $start -Background -RequestId $requestId
    }

    $deadline = (Get-Date).AddSeconds(215)
    do {
        if ($failureMarker -and (Test-Path -LiteralPath $failureMarker -PathType Leaf)) {
            throw (Get-Content -LiteralPath $failureMarker -Raw -Encoding UTF8)
        }
        if (!$vulkan -and !(GuestReady) -and (BridgeListening)) {
            $previous = $ErrorActionPreference
            try {
                $ErrorActionPreference = 'Continue'
                $connection = & $adb -P 15037 connect $serial 2>$null
                if ($connection -match 'offline|already connected' -and !(GuestReady)) {
                    & $adb -P 15037 disconnect $serial 2>$null | Out-Null
                }
            } finally {
                $ErrorActionPreference = $previous
            }
        }
        if (GuestReady) {
            $previous = $ErrorActionPreference
            try {
                $ErrorActionPreference = 'Continue'
                $completed = & $adb @guest shell getprop sys.boot_completed 2>$null
                if ($vulkan -and $completed -eq '1' -and
                    (& $adb @guest shell getprop debug.hwui.renderer 2>$null) -ne 'skiavk') {
                    $completed = $null
                }
            } finally {
                $ErrorActionPreference = $previous
            }
            if ($completed -eq '1') { break }
        }
        if ($vulkan -and $bootRequestedAt) {
            $bootRun = Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'Runs') -Directory -ErrorAction SilentlyContinue |
                Where-Object CreationTimeUtc -ge $bootRequestedAt | Sort-Object CreationTimeUtc -Descending |
                Select-Object -First 1
            if ($bootRun) {
                $bootResult = Join-Path $bootRun.FullName 'Android.json'
                $status = Get-Content -LiteralPath $bootResult -Raw -ErrorAction SilentlyContinue |
                    ConvertFrom-Json -ErrorAction SilentlyContinue
                if ($status.FinishedAt -and ($status.Error -or $status.Guest.NtStatus -ne '0x00000000')) {
                    throw "Android startup failed. $($status.Error) See $bootResult."
                }
            }
        }
        Start-Sleep -Seconds 2
    } while ((Get-Date) -lt $deadline)
    if ($completed -ne '1') { throw 'The Gunyah Android guest is unavailable.' }

    $packages = & $adb @guest shell cmd package list packages -3
    if (!$SystemFiles -and !$androidSettings -and
        ($LASTEXITCODE -ne 0 -or $packages -notcontains "package:$Package")) {
        throw "Package is not an installed third-party Android app: $Package."
    }

    $env:ADB_SERVER_SOCKET = 'tcp:127.0.0.1:15037'
    $env:ADB = $adb
    $arguments = @('--serial', $serial, '--force-adb-forward', '--no-audio', '--no-clipboard-autosync',
        '--keep-active', '--max-fps=30', '--video-bit-rate=3M', ('--window-title="{0}"' -f $windowTitle))
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
    $log = Join-Path $logs "$stamp-$Package"
    if ($SettingsPage) {
        # The guest Settings app needs its primary display for a stable HWUI surface.
        # A single mirror window follows these system links while apps keep their virtual displays.
        [string[]] $intent = switch ($SettingsPage) {
            Developer { @('android.settings.APPLICATION_DEVELOPMENT_SETTINGS') }
            Privacy { @('android.settings.PRIVACY_SETTINGS') }
            Legal { @('android.settings.LICENSE') }
            AppDetails { @('android.settings.APPLICATION_DETAILS_SETTINGS', '-d', "package:$Package") }
        }
        $result = & $adb @guest shell am start -W --display 0 -a @intent
        $result | Set-Content -LiteralPath "$log.intent.txt"
        if ($LASTEXITCODE -ne 0 -or $result -match '^Error|^Status: (?!ok)') {
            throw "Android did not open the requested settings page. See $log.intent.txt."
        }
        # A new encoder starts with the requested Settings activity, even if the old mirror stopped updating.
        if ($existing) {
            $existing.CloseMainWindow() | Out-Null
            if (!$existing.WaitForExit(2500)) { throw 'The previous Android settings window did not close.' }
        }
        $arguments += '--display-id=0'
    } else {
        $mainActivity = @('-a','android.intent.action.MAIN','-c','android.intent.category.LAUNCHER')
        $componentPattern = '^' + [regex]::Escape($Package) + '/[A-Za-z0-9_.$]+$'
        $resolved = & $adb @guest shell cmd package resolve-activity --brief @mainActivity -p $Package
        $component = $resolved | Where-Object { $_ -cmatch $componentPattern } | Select-Object -First 1
        if (!$component) {
            # Packages with equally ranked launcher aliases can resolve to Android's chooser.
            $resolved = & $adb @guest shell cmd package query-activities --brief --components @mainActivity -p $Package
            $component = $resolved | Where-Object { $_ -cmatch $componentPattern } | Select-Object -First 1
        }
        if ($LASTEXITCODE -ne 0 -or !$component) { throw "Android has no launchable activity for $Package." }
        if ($direct) {
            foreach ($file in $directViewer,(Join-Path $directRoot 'DirectDisplay.jar'),(Join-Path $directRoot 'libwsadirect.so')) {
                if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing direct window file $file." }
            }
            $guestPath = '/data/local/tmp/wsa-direct-' + [guid]::NewGuid().ToString('N')
            $launched = $false
            try {
                & $adb @guest shell 'input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard'
                & $adb @guest shell mkdir $guestPath
                if ($LASTEXITCODE) { throw 'Could not create the Android display helper directory.' }
                foreach ($file in 'DirectDisplay.jar','libwsadirect.so') {
                    & $adb @guest push (Join-Path $directRoot $file) "$guestPath/$file"
                    if ($LASTEXITCODE) { throw "Could not copy $file into the Android guest." }
                }
                & $adb @guest shell chmod 444 "$guestPath/DirectDisplay.jar" "$guestPath/libwsadirect.so"
                if ($LASTEXITCODE) { throw 'Could not prepare the Android direct display helper.' }
                $directLog = "$log.direct.txt"
                $directArguments = @($adb,$serial,$guestPath,$component,$windowTitle,$directLog) |
                    ForEach-Object { '"{0}"' -f $_ }
                $window = Start-Process -FilePath $directViewer -ArgumentList $directArguments -PassThru
                $deadline = (Get-Date).AddSeconds(25)
                do {
                    if ($window.HasExited) { break }
                    if ((Test-Path -LiteralPath $directLog) -and
                        (Select-String -LiteralPath $directLog -Pattern '^(WINDOW-SIZE |WINDOW-FRAMES [1-9][0-9]* )' -Quiet) -and
                        (Select-String -LiteralPath $directLog -Pattern '^Status: ok' -Quiet)) {
                        $launched = $true
                        return
                    }
                    Start-Sleep -Milliseconds 250
                } while ((Get-Date) -lt $deadline)
                if (!$window.HasExited) { $window.CloseMainWindow() | Out-Null }
                throw "The direct Android window did not start. See $directLog."
            } finally {
                if (!$launched) {
                    & $adb @guest shell rm -f "$guestPath/DirectDisplay.jar" "$guestPath/libwsadirect.so"
                    & $adb @guest shell rmdir $guestPath
                }
            }
        }
        $arguments += @('--new-display=640x480/160','--flex-display','--no-vd-system-decorations')
        if ($vulkan) { $arguments += '--max-size=4096' }
    }
    $launch = @{ FilePath=$scrcpy; ArgumentList=$arguments; WindowStyle='Hidden'
                 RedirectStandardOutput="$log.txt"; RedirectStandardError="$log.errors.txt" }
    # Keep launches serialized until scrcpy has loaded the guest-side server.
    # Parallel startup can replace or remove the shared server while another
    # process is still loading it.
    $window = Start-Process @launch -PassThru
    $startupDeadline = (Get-Date).AddSeconds(30)
    $displayId = $null
    do {
        $window.Refresh()
        if ($window.HasExited) { throw "The Android window did not start. See $log.errors.txt." }
        if ($window.MainWindowHandle) {
            if ($SettingsPage) { break }
            $display = Select-String -LiteralPath "$log.txt" -Pattern 'New display: .*\(id=(\d+)\)' | Select-Object -First 1
            if ($display) { $displayId = [int]$display.Matches[0].Groups[1].Value; break }
        }
        Start-Sleep -Milliseconds 250
    } while ((Get-Date) -lt $startupDeadline)
    if (!$window.MainWindowHandle -or (!$SettingsPage -and !$displayId)) {
        if (!$window.HasExited) { $window.Kill() }
        throw "The Android app window did not become ready. See $log.errors.txt."
    }
    if (!$SettingsPage) {
        # The scrcpy client window and virtual display can appear in either order.
        # Send Android's launch intent only once the selected display exists.
        $result = & $adb @guest shell am start -W --display $displayId @mainActivity -n "'$component'"
        $result | Set-Content -LiteralPath "$log.intent.txt"
        if ($LASTEXITCODE -ne 0 -or $result -match '^Error|^Status: (?!ok)') {
            $window.CloseMainWindow() | Out-Null
            throw "Android did not launch $Package on display $displayId. See $log.intent.txt."
        }
    }
} catch {
    $failure = '{0:o} {1} {2}' -f (Get-Date), $Package, $_.Exception.Message
    Add-Content -LiteralPath (Join-Path $logs 'LaunchErrors.log') -Value $failure -Encoding UTF8 -ErrorAction SilentlyContinue
    throw
} finally {
    if ($failureMarker) { Remove-Item -LiteralPath $failureMarker -ErrorAction SilentlyContinue }
    if ($launchLock) { $launchLock.Dispose() }
}
