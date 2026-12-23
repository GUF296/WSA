# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [switch] $Headless,
    [switch] $Capture,
    [switch] $Background,
    [switch] $DesktopRequest,
    [switch] $ShowPlan,
    [switch] $D3D12Renderer,
    [switch] $TraceGraphicsMemory,
    [switch] $ProducerWindow,
    [switch] $TestDisplayDma,
    [switch] $ReuseProducerWindow,
    [switch] $OptimalWindow,
    [switch] $AhbLease,
    [string] $RendererDirectory,
    [ValidateSet(0,250,600,950)][int] $FencePollUs = 0,
    [ValidateRange(0,16384)][int] $MemoryMiB = 0,
    [ValidateRange(0,8)][int] $CpuCount = 0,
    [ValidateRange(0,65535)][int] $AdbPort = 15555,
    [string] $AdbExe,
    [string] $Disk,
    [guid] $RequestId
)

$ErrorActionPreference = 'Stop'
# The packaged client and app shortcuts run with a hidden console. Return
# early failures to the originating app and surface them once to the user.
trap {
    $reason = $_.Exception.Message
    if ($Background -and !$ShowPlan) {
        if ($RequestId) {
            $marker = Join-Path $PSScriptRoot ('AppRuns\' + $RequestId.ToString('N') + '.failed')
            try {
                [IO.Directory]::CreateDirectory((Split-Path $marker -Parent)) | Out-Null
                [IO.File]::WriteAllText($marker, $reason, [Text.Encoding]::UTF8)
                # The requester owns the loading window and displays this error.
                # Do not leave a second modal dialog in the hidden host process.
            } catch { Write-Warning $_.Exception.Message }
        } else {
            Add-Type -AssemblyName PresentationFramework
            [System.Windows.MessageBox]::Show($reason, '适用于 Android™ 的 Windows 子系统', 'OK', 'Error') | Out-Null
        }
    }
    break
}
if ($Headless -and ($Background -or $MemoryMiB -or $CpuCount -gt 1)) {
    throw 'Background app launch and hardware profiles require graphical Android.'
}
if ($Background -and !$AdbPort) { throw 'Background app launch needs its local ADB bridge.' }
if ($Headless -and !$PSBoundParameters.ContainsKey('AdbPort')) { $AdbPort = 0 }
if ($AdbPort -and ($Headless -or $AdbPort -lt 1024)) {
    throw 'Choose graphical mode and a loopback port between 1024 and 65535.'
}
$adbServerPort = 15037
$vulkanDisk = Join-Path $PSScriptRoot 'WSA.vulkan.disk'
$vulkan = !$Headless -and (Test-Path -LiteralPath $vulkanDisk -PathType Leaf)
$diskConfig = if ($vulkan) { $vulkanDisk } else { Join-Path $PSScriptRoot 'WSA.disk' }
if ($D3D12Renderer -and !$vulkan) { throw 'The D3D12 renderer requires the Vulkan test profile.' }
if ($RendererDirectory -and !$vulkan) { throw 'A custom renderer requires the Vulkan test profile.' }
if ($vulkan -and !$AdbPort) { throw 'The Vulkan profile needs its local ADB bridge.' }
if (!$vulkan -and ($CpuCount -gt 2 -or $MemoryMiB -notin @(0,2048,2304,2560,4096))) {
    throw 'Additional hardware profiles require the Vulkan runtime.'
}
if (!$Disk) {
    $Disk = if (Test-Path -LiteralPath $diskConfig -PathType Leaf) {
        (Get-Content -LiteralPath $diskConfig -Raw).Trim()
    } else {
        Join-Path $PSScriptRoot 'Android.raw'
    }
    if (![IO.Path]::IsPathRooted($Disk)) { $Disk = Join-Path $PSScriptRoot $Disk }
}
$diskPath = (Get-Item -LiteralPath $Disk).FullName
if ($AhbLease -and !$OptimalWindow) {
    throw 'AHB handoff requires the isolated optimal Vulkan display profile.'
}
if ($FencePollUs -and !$AhbLease) { throw 'Fence polling requires the AHB handoff test renderer.' }
if ($OptimalWindow -and !$ReuseProducerWindow) {
    throw 'Optimal presentation needs the isolated producer and DMA test profile.'
}
if ($ReuseProducerWindow -and !$TestDisplayDma) {
    throw 'Window reuse is only available with the isolated display DMA profile.'
}
if ($TestDisplayDma -and !$ProducerWindow) {
    throw 'The restricted DMA test requires the producer renderer and its test disk.'
}
if ($ProducerWindow) {
    $testDisk = Join-Path $PSScriptRoot 'Validation\VirtIO3D\Android-21\Android-test.raw'
    if (!$vulkan -or $D3D12Renderer -or $Headless -or $Capture -or !$Background) {
        throw 'Producer testing requires the background native Vulkan profile.'
    }
    if ($diskPath -ne $testDisk) { throw 'Use the Android-test.raw virtual disk copy for producer testing.' }
    if (!(Test-Path -LiteralPath "$PSScriptRoot\DirectWindow\VulkanWindow.enabled") -or
        (Test-Path -LiteralPath "$PSScriptRoot\DirectWindow\MappedColorBuffer.disabled")) {
        throw 'Enable native windows and linear ColorBuffers before testing producer presentation.'
    }
    if (!$ShowPlan) {
        $running = Get-Service -Name PianoGunyahRmProbeGpu -ErrorAction SilentlyContinue
        if ($running -and $running.Status -ne 'Stopped') { throw 'A guest is already running. No second guest was started.' }
    }
    $TraceGraphicsMemory = $true
}
if ($vulkan -and $diskPath -eq (Join-Path $PSScriptRoot 'Android.raw')) {
    throw 'Point WSA.vulkan.disk to the Android virtual disk copy.'
}
if ($AdbPort) {
    if (!$AdbExe) { $AdbExe = Join-Path $PSScriptRoot 'Platform-Tools\adb.exe' }
    $adbPath = (Get-Item -LiteralPath $AdbExe).FullName
}
$legacy = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
$originalMemory = $null
if (!$Headless -and !$MemoryMiB) {
    $settingsPackage = & (Join-Path $PSScriptRoot 'Get-WSASettingsPackage.ps1')
    if ($settingsPackage) {
        try {
            if ($PSVersionTable.PSEdition -eq 'Core') {
                $read = '([Windows.Management.Core.ApplicationDataManager, Windows.Management.Core, ContentType=WindowsRuntime]::CreateForPackageFamily(''{0}'')).LocalSettings.Values[''VMMemoryAllocation'']' -f $settingsPackage.PackageFamilyName
                $originalMemory = & $legacy -NoProfile -Command $read
                if ($LASTEXITCODE) { throw 'Windows PowerShell could not query package settings.' }
            } else {
                $appData = [Windows.Management.Core.ApplicationDataManager, Windows.Management.Core, ContentType=WindowsRuntime]::CreateForPackageFamily(
                    $settingsPackage.PackageFamilyName)
                $originalMemory = $appData.LocalSettings.Values['VMMemoryAllocation']
            }
        } catch {
            throw "无法读取 Android 子系统的内存设置。$($_.Exception.Message)"
        }
    }
}
$smpRuntime = Join-Path $PSScriptRoot 'Runtime-Smp'
$largeDmaRuntime = Join-Path $PSScriptRoot 'Runtime-LargeDMA'
$smpPacket = Join-Path $PSScriptRoot 'Android-Desktop-2C-2560.pgv'
$vulkanRuntime = Join-Path $PSScriptRoot 'Runtime-Vulkan'
if ($originalMemory -and ([uint64]$originalMemory % 1MB)) { throw '内存设置必须为整数 MiB。' }
$requestedMiB = if ($originalMemory) { [int]([uint64]$originalMemory / 1MB) }
if ($vulkan) {
    # A profile delta contains no kernel. Resolve it relative to the isolated
    # test base when testing the large restricted-DMA allocator.
    $bootRoot = $vulkanRuntime
    if ($TestDisplayDma) {
        $bootRoot = Join-Path $PSScriptRoot 'Validation\Dma-Swiotlb\Boot'
        $testBase = Join-Path $bootRoot 'Android-2C-2048.pgv'
        if (!(Test-Path -LiteralPath $testBase -PathType Leaf)) {
            throw 'The test profile requires its matching SWIOTLB guest kernel.'
        }
    }
    $displayDma = $TestDisplayDma -or (!$D3D12Renderer -and !$ProducerWindow -and
        (Test-Path -LiteralPath (Join-Path $vulkanRuntime 'Profiles-Display') -PathType Container) -and
        (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'DirectWindow\VulkanWindow.enabled') -PathType Leaf) -and
        !(Test-Path -LiteralPath (Join-Path $PSScriptRoot 'DirectWindow\DisplayDma.disabled') -PathType Leaf))
    $resources = & (Join-Path $PSScriptRoot 'Get-WSAResourcePlan.ps1') -Runtime $bootRoot -CpuCount $CpuCount `
        -MemoryMiB $MemoryMiB -SettingsMemoryMiB $requestedMiB -DisplayDma:$displayDma -PlanOnly:$ShowPlan
    $CpuCount = $resources.CpuCount
    $MemoryMiB = $resources.InitialMemoryMiB
}
if (!$CpuCount) {
    $CpuCount = if (!$Headless -and (Test-Path -LiteralPath $smpPacket -PathType Leaf) -and
        (Test-Path -LiteralPath (Join-Path $smpRuntime 'Run-PianoGunyahRmProbe.ps1') -PathType Leaf)) { 2 } else { 1 }
}
$useLargeDma = !$vulkan -and $CpuCount -eq 2 -and
    (Test-Path -LiteralPath (Join-Path $largeDmaRuntime 'Run-PianoGunyahRmProbe.ps1') -PathType Leaf)
function Get-GuestPacket([int] $MiB) {
    if ($vulkan) { return $resources.BootPackets[0] }
    if ($Headless) { return (Join-Path $PSScriptRoot 'Android-Headless.pgv') }
    if (!$MiB) { $MiB = 2560 }
    if ($useLargeDma) {
        $largeDmaPacket = Join-Path $PSScriptRoot "Android-Desktop-2C-$MiB-LargeDMA.pgv"
        if (Test-Path -LiteralPath $largeDmaPacket -PathType Leaf) { return $largeDmaPacket }
    }
    $name = if ($CpuCount -eq 2) { "Android-Desktop-2C-$MiB.pgv" }
        elseif ($MiB -eq 2560) { 'Android-Desktop.pgv' }
        else { "Android-Desktop-$MiB.pgv" }
    Join-Path $PSScriptRoot $name
}
if (!$vulkan -and $originalMemory) {
    $MemoryMiB = $requestedMiB
    if (!(Test-Path -LiteralPath (Get-GuestPacket $MemoryMiB) -PathType Leaf)) {
        throw "没有适用于 $CpuCount 个虚拟处理器、$MemoryMiB MiB 内存的启动包。内存设置未更改。"
    }
}
$runtime = if ($Headless) {
    Join-Path $PSScriptRoot 'Runtime-Headless'
} elseif ($vulkan) {
    $vulkanRuntime
} elseif ($useLargeDma) {
    $largeDmaRuntime
} elseif ($CpuCount -eq 2 -or $MemoryMiB -eq 4096) {
    $smpRuntime
} else {
    Join-Path $PSScriptRoot 'Runtime'
}
$runner = Join-Path $runtime 'Run-PianoGunyahRmProbe.ps1'
if ($TestDisplayDma) {
    $runner = Join-Path $bootRoot 'Host\Run-PianoGunyahRmProbe.ps1'
    if ($OptimalWindow) { $runner = Join-Path $bootRoot 'Host-Optimal\Run-PianoGunyahRmProbe.ps1' }
}
$guest = Get-GuestPacket $MemoryMiB
$bootFiles = @($diskPath, $guest, $runner)
if ($vulkan) {
    $renderer = Join-Path $runtime $(if ($D3D12Renderer) { 'Renderer-D3D12' } elseif ($ProducerWindow) { 'Renderer-Producer' } else { 'Renderer' })
    if ($ReuseProducerWindow) { $renderer = Join-Path $bootRoot 'Renderer-Reuse' }
    if ($OptimalWindow) { $renderer = Join-Path $bootRoot 'Renderer-Optimal' }
    if ($AhbLease) { $renderer = Join-Path $bootRoot 'Renderer-AhbLease' }
    if ($RendererDirectory) { $renderer = (Get-Item -LiteralPath $RendererDirectory).FullName }
    if ($ProducerWindow) { $bootFiles += Join-Path $renderer 'Watch-WSAProducerBoot.ps1' }
    $bootFiles += Join-Path $renderer 'gfxstream_backend.dll'
    $bootFiles += Join-Path $PSScriptRoot 'Watch-WSASettings.ps1'
}
foreach ($path in $bootFiles) {
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing WSA runtime file $path." }
}
$initialMiB = if ($MemoryMiB) { $MemoryMiB } else { 2560 }
if ($ShowPlan) {
    [pscustomobject]@{
        Renderer = $(if ($D3D12Renderer) { 'Vulkan over D3D12' } elseif ($vulkan) { 'Vulkan' } else { 'Default' })
        CpuCount = $CpuCount
        ProducerWindow = [bool]$ProducerWindow
        ReuseProducerWindow = [bool]$ReuseProducerWindow
        OptimalWindow = [bool]$OptimalWindow
        AhbLease = [bool]$AhbLease
        FencePollUs = $FencePollUs
        RendererDll = $(if ($vulkan) { Join-Path $renderer 'gfxstream_backend.dll' })
        SettingsMemoryMiB = $requestedMiB
        RequestedMemoryMiB = $resources.RequestedMemoryMiB
        AvailableMiB = $resources.AvailableMiB
        CanAllocateNow = $resources.CanAllocateNow
        DmaPoolMiB = $resources.DmaPoolMiB
        GpuBarMiB = $resources.GpuBarMiB
        AttemptsMiB = $resources.AttemptsMiB
        InitialMemoryMiB = $(if (!$Headless) { $initialMiB })
        Driver = $runner
        Disk = $diskPath
        BootPackets = @($guest)
    }
    return
}
if (!$ShowPlan -and !$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $launchArguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $PSCommandPath),
                        '-AdbPort', $AdbPort, '-Disk', ('"{0}"' -f $diskPath))
    if ($RequestId) { $launchArguments += @('-RequestId', $RequestId.ToString('N')) }
    if ($Headless) { $launchArguments += '-Headless' }
    if ($Capture) { $launchArguments += '-Capture' }
    if ($Background) { $launchArguments += '-Background' }
    if ($D3D12Renderer) { $launchArguments += '-D3D12Renderer' }
    if ($ProducerWindow) { $launchArguments += '-ProducerWindow' }
    if ($TestDisplayDma) { $launchArguments += '-TestDisplayDma' }
    if ($ReuseProducerWindow) { $launchArguments += '-ReuseProducerWindow' }
    if ($OptimalWindow) { $launchArguments += '-OptimalWindow' }
    if ($AhbLease) { $launchArguments += '-AhbLease' }
    if ($RendererDirectory) { $launchArguments += @('-RendererDirectory', ('"{0}"' -f $RendererDirectory)) }
    if ($FencePollUs) { $launchArguments += @('-FencePollUs',$FencePollUs) }
    if ($TraceGraphicsMemory) { $launchArguments += '-TraceGraphicsMemory' }
    if ($MemoryMiB) { $launchArguments += @('-MemoryMiB',$MemoryMiB) }
    if ($CpuCount) { $launchArguments += @('-CpuCount',$CpuCount) }
    if ($AdbPort) { $launchArguments += @('-AdbExe', ('"{0}"' -f $adbPath)) }
    if ($vulkan -and !$DesktopRequest) {
        # Start the host renderer outside the Settings MSIX DLL search context.
        $shell = New-Object -ComObject Shell.Application
        $desktopWindow = 0
        $desktop = $shell.Windows().FindWindowSW(0, 0, 8, [ref]$desktopWindow, 1)
        if (!$desktop) { throw 'The Windows desktop is unavailable for launching the Vulkan host.' }
        if ($Background -and $RequestId) {
            # Shell.Application returns before the UAC decision. Use the
            # standard-user desktop process to observe the result of RunAs.
            # DesktopRequest is deliberately not forwarded to the elevated host.
            $desktop.Document.Application.ShellExecute($legacy, (($launchArguments + '-DesktopRequest') -join ' '), $PSScriptRoot, 'open', 0)
        } else {
            $desktop.Document.Application.ShellExecute($legacy, ($launchArguments -join ' '), $PSScriptRoot, 'runas', 0)
        }
    } else {
        try {
            Start-Process -FilePath $legacy -ArgumentList $launchArguments -Verb RunAs -WindowStyle Hidden -ErrorAction Stop
        } catch {
            $cause = $_.Exception.GetBaseException()
            if ($cause -is [ComponentModel.Win32Exception] -and $cause.NativeErrorCode -eq 1223) {
                throw '未确认 Windows 提权请求，Android 未启动。'
            }
            throw
        }
    }
    return
}
$results = Join-Path $PSScriptRoot ('Runs\' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $results -Force | Out-Null
$window = $null
$observer = $null
$bridge = $null
$settingsBridge = $null
Start-Transcript -LiteralPath (Join-Path $results 'Launch.log') | Out-Null
try {
    if ($vulkan) {
        if ($TestDisplayDma) {
            $resources | Add-Member -NotePropertyMembers @{
                Disk = $diskPath
                ReuseProducerWindow = [bool]$ReuseProducerWindow
                OptimalWindow = [bool]$OptimalWindow
                AhbLease = [bool]$AhbLease
                FencePollUs = $FencePollUs
                RendererDll = Join-Path $renderer 'gfxstream_backend.dll'
            }
        }
        $resources | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $results 'Resources.json') -Encoding UTF8
        Write-Host "Requested $($resources.RequestedMemoryMiB) MiB, available $($resources.AvailableMiB) MiB, starting with $MemoryMiB MiB."
    } elseif ($originalMemory) {
        Write-Host "SettingsApp requested $requestedMiB MiB. Starting Android with $MemoryMiB MiB."
    }
    if ($AdbPort) {
        $bridgePath = Join-Path $runtime 'WsaAdbBridge.exe'
        if (!(Test-Path -LiteralPath $bridgePath -PathType Leaf)) {
            $bridgePath = Join-Path $PSScriptRoot 'WsaAdbBridge.exe'
        }
        $bridgeArguments = @($AdbPort, $PID)
        if ($vulkan) { $bridgeArguments += '--gpu-probe' }
        $deadline = (Get-Date).AddSeconds(5)
        do {
            $bridge = Start-Process -FilePath $bridgePath -ArgumentList $bridgeArguments -WindowStyle Hidden -PassThru
            if (!$bridge.WaitForExit(300)) { break }
            if ($bridge.ExitCode -ne 3 -or (Get-Date) -ge $deadline) {
                throw "Unable to listen on the local ADB port $AdbPort (exit $($bridge.ExitCode))."
            }
            $bridge.Dispose()
            Start-Sleep -Milliseconds 250
        } while ($true)
    }
    if (!$Headless) {
        $viewer = Join-Path $PSScriptRoot 'WsaWindow.exe'
        $viewerStart = @{ FilePath=$viewer; PassThru=$true }
        $deviceArgument = @()
        if ($vulkan) { $deviceArgument = @('--gpu-probe') }
        if ($Background) {
            $viewerStart.ArgumentList = $deviceArgument + @('--keep-alive')
            $viewerStart.WindowStyle = 'Hidden'
        } elseif ($AdbPort) {
            $viewerStart.ArgumentList = $deviceArgument + @('--input', ('"{0}"' -f $adbPath), $adbServerPort, $AdbPort)
        }
        $window = Start-Process @viewerStart
        if ($Capture) {
            $shot = Join-Path $results 'Android.png'
            $observer = Start-Process -FilePath $viewer -ArgumentList ($deviceArgument + @('--capture', ('"{0}"' -f $shot))) -WindowStyle Hidden -PassThru
        }
    }
    $watchSettings = Join-Path $PSScriptRoot 'Watch-WSASettings.ps1'
    if ($AdbPort -and (Test-Path -LiteralPath $watchSettings -PathType Leaf)) {
        $watchArguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"{0}"' -f $watchSettings),
                            '-AdbPath', ('"{0}"' -f $adbPath), '-AdbPort', $AdbPort)
        if ($Background) { $watchArguments += '-Background' }
        if ($runtime -in @($smpRuntime,$largeDmaRuntime,$vulkanRuntime)) { $watchArguments += '-DeveloperBridge' }
        if ($vulkan) { $watchArguments += '-Vulkan' }
        $watch = @{ FilePath=$legacy; ArgumentList=$watchArguments; WindowStyle='Hidden'; PassThru=$true
                    RedirectStandardOutput=(Join-Path $results 'Settings.log')
                    RedirectStandardError=(Join-Path $results 'Settings.errors.log') }
        $settingsBridge = Start-Process @watch
    }
    if ($vulkan) {
        $env:ANDROID_EMU_VK_DISABLE_DEFERRED_COMMANDS = '1'
        $env:ANDROID_EMU_VK_DISABLE_USE_CREATE_RESOURCES_WITH_REQUIREMENTS = '1'
        $env:ANDROID_EMU_VK_LOADER_PATH = Join-Path ([Environment]::SystemDirectory) 'vulkan-1.dll'
        $env:VK_LOADER_DEBUG = 'warn,error'
        $env:GFXSTREAM_GUNYAH_PRODUCER_WINDOW = if ($ProducerWindow) { '1' } else { '0' }
        $env:GFXSTREAM_GUNYAH_REUSE_WINDOW = if ($ReuseProducerWindow) { '1' } else { '0' }
        $env:GFXSTREAM_GUNYAH_OPTIMAL_WINDOW = if ($OptimalWindow) { '1' } else { '0' }
        $env:GFXSTREAM_GUNYAH_AHB_LEASE = if ($AhbLease) { '1' } else { '0' }
        $env:GFXSTREAM_GUNYAH_FENCE_POLL_US = [string]$FencePollUs
        $env:WSA_GUNYAH_DISPLAY_TIMING = if ($TestDisplayDma) { '1' } else { '0' }
        if ($TraceGraphicsMemory) { $env:GFXSTREAM_GUNYAH_TRACE_MEMORY = '1' }
        if ($D3D12Renderer) {
            $env:VK_LOADER_DRIVERS_SELECT = 'dzn_icd.arm64.json'
            $env:ANDROID_EMU_VK_SELECT_GPU = 'Adreno 830'
            $env:GFXSTREAM_GUNYAH_STAGED_AHB = '0'
            $env:GFXSTREAM_GUNYAH_CACHE_COLORBUFFER_READBACK = '0'
        } else {
            $env:VK_LOADER_DRIVERS_SELECT = 'qcvk_icd_arm64x.json'
            $env:GFXSTREAM_GUNYAH_STAGED_AHB = '1'
            $env:GFXSTREAM_GUNYAH_CACHE_COLORBUFFER_READBACK = '1'
        }
        $nativeWindow = Join-Path $PSScriptRoot 'DirectWindow\VulkanWindow.enabled'
        $nativePresent = Test-Path -LiteralPath $nativeWindow -PathType Leaf
        $env:WSA_GUNYAH_NATIVE_PRESENT = if ($nativePresent) { '1' } else { '0' }
        $keepScanout = Join-Path $PSScriptRoot 'DirectWindow\KeepPrimaryScanout.enabled'
        $env:WSA_GUNYAH_APP_WINDOWS = if ($Background -and !$Capture -and $nativePresent -and
            !$D3D12Renderer -and !(Test-Path -LiteralPath $keepScanout -PathType Leaf)) { '1' } else { '0' }
        # The mapped path is specific to the native Vulkan ICD. Retain a
        # per-runtime rollback switch for hardware/guest regression tests.
        $disableMapped = Join-Path $PSScriptRoot 'DirectWindow\MappedColorBuffer.disabled'
        $env:GFXSTREAM_GUNYAH_LINEAR_COLORBUFFER = if ($nativePresent -and !$D3D12Renderer -and
            !(Test-Path -LiteralPath $disableMapped -PathType Leaf)) { '1' } else { '0' }
    }
    Write-Host ("Starting Android with {0} vCPU(s) and {1}." -f $CpuCount,[IO.Path]::GetFileName($guest))
    $resultPath = Join-Path $results 'Android.json'
    if ($vulkan) {
        $attempt = [ordered]@{ CpuCount = $CpuCount; MemoryMiB = $MemoryMiB; Attempt = 1 }
        $attempt | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $results 'Attempt.json') -Encoding UTF8
    }
    $guestArguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $runner,
                        '-GuestPacket', $guest, '-Disk', $diskPath, '-ResultPath', $resultPath)
    if ($vulkan) {
        $guestArguments += @('-RendererDirectory',$renderer,'-UpstreamRenderer')
        $runnerStart = @{
            FilePath = $legacy
            ArgumentList = $guestArguments | ForEach-Object { '"{0}"' -f $_ }
            WindowStyle = 'Hidden'
            PassThru = $true
            RedirectStandardOutput = Join-Path $results 'Host.log'
            RedirectStandardError = Join-Path $results 'GPU.log'
        }
        $runnerProcess = Start-Process @runnerStart
        if ($ProducerWindow) {
            try {
                & (Join-Path $renderer 'Watch-WSAProducerBoot.ps1') -Runner $runnerProcess -LogDirectory $results
            } catch {
                Write-Warning ("Could not monitor guest boot. " + $_.Exception.Message)
            }
        }
        $runnerProcess.WaitForExit()
        $code = $runnerProcess.ExitCode
        $runnerProcess.Dispose()
    } else {
        & $legacy @guestArguments
        $code = $LASTEXITCODE
    }
    if ($code -ne 0) {
        $result = Get-Content -LiteralPath $resultPath -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json
        if ($result.Guest.Stage -eq 'Allocate memory') {
            throw "Windows 未能为 Android 分配所选的 $MemoryMiB MiB 内存。请释放内存后重试，或在高级设置中选择较小的值。"
        }
        throw "Android 子系统运行失败。$($result.Guest.Stage) $($result.Guest.NtStatus) $($result.Error) $results"
    }
} finally {
    if ($settingsBridge -and !$settingsBridge.HasExited) { $settingsBridge.Kill() }
    if ($bridge -and !$bridge.HasExited) { $bridge.Kill() }
    if ($window -and !$window.HasExited) {
        if ($Background) { $window.Kill() } else { $window.CloseMainWindow() | Out-Null }
    }
    if ($observer -and !$observer.HasExited) {
        if (!$observer.WaitForExit(3500)) { $observer.Kill() }
    }
    Stop-Transcript | Out-Null
}
