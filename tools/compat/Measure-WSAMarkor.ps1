# SPDX-License-Identifier: BSD-2-Clause-Patent
# Requires an existing test guest and an open Markor window. No driver start.
[CmdletBinding()]
param(
    [string]$Root = "$env:USERPROFILE\Desktop\WSA",
    [ValidateRange(600,4096)][int]$Width = 1295,
    [ValidateRange(600,4096)][int]$Height = 989,
    [ValidateRange(6,40)][int]$Seconds = 12,
    [switch]$SkipDesktop,
    [switch]$KeepVisible,
    [switch]$Continuous,
    [switch]$WindowInput,
    [string]$DesktopSampler,
    [string]$Analyze
)
$ErrorActionPreference = 'Stop'
function Get-FrameRate([string[]]$Lines,[string]$Name) {
    $n = 0; $frames = 0L; $duration = 0.0
    foreach ($line in $Lines) {
        if ($line -match ("^$Name (\d+) ([\d.]+) (\d+)$")) {
            if (++$n -eq 1) { continue } # Partial interval may include idle time.
            $frames += [long]$Matches[1]
            $duration += [double]$Matches[2]
        }
    }
    if ($duration -gt 0) { [math]::Round($frames/$duration,2) }
}
function Read-DisplayResult([string]$Directory) {
    $lines = Get-Content -LiteralPath "$Directory\window.txt"
    $stats = Get-Content -LiteralPath "$Directory\frames.txt"
    $desktopHz = $null
    $freshHz = $null
    if (Test-Path -LiteralPath "$Directory\desktop.csv") {
        $rows = @(Import-Csv -LiteralPath "$Directory\desktop.csv")
        # The current DXGI sampler checks the actual window at the sampled
        # points. Older builds only record foreground ownership.
        $column = if ($rows.Count -and $rows[0].PSObject.Properties['visible']) { 'visible' } else { 'foreground' }
        $detail = $rows.Count -and (!$rows[0].PSObject.Properties['detail'] -or ($rows.detail -contains '1'))
        if ($rows.Count -gt 1 -and $detail -and !($rows | Where-Object { $_.$column -ne '1' })) {
            $elapsed = [double]$rows[-1].seconds - [double]$rows[0].seconds
            $changes = ($rows | Select-Object -Skip 1 | Measure-Object changed -Sum).Sum
            if ($elapsed -gt 0) { $desktopHz = [math]::Round($changes/$elapsed,2) }
            if ($elapsed -gt 0 -and $rows[0].PSObject.Properties['fresh8']) {
                $fresh = ($rows | Select-Object -Skip 1 | Measure-Object fresh8 -Sum).Sum
                $freshHz = [math]::Round($fresh/$elapsed,2)
            }
        }
    }
    $asyncCount = 0L; $syncCount = 0L; $submitCost = 0.0; $nativeFailures = $null; $nativeSkipped = $null
    $timing = foreach ($line in $lines) {
        if ($line -match '^NDK-TIMES submitMs=([\d.]+) async=(\d+) sync=(\d+) failures=(\d+)') {
            $asyncCount += [long]$Matches[2]
            $syncCount += [long]$Matches[3]
            $submitCost += [double]$Matches[1] * ([long]$Matches[2] + [long]$Matches[3])
            $nativeFailures = [int]$Matches[4]
            if ($line -match ' superseded=(\d+)') { $nativeSkipped += [int]$Matches[1] }
        }
        if ($line -match '^FRAME-TIMES acquireMs=([\d.]+) publishMs=([\d.]+) superseded=(\d+) failures=(\d+)') {
            [pscustomobject]@{Acquire=[double]$Matches[1]; Publish=[double]$Matches[2]; Dropped=[int]$Matches[3]; Errors=[int]$Matches[4]}
        }
    }
    [pscustomobject]@{
        ScrollPattern = if (Test-Path -LiteralPath "$Directory\scroll.txt") { (Get-Content -LiteralPath "$Directory\scroll.txt" -First 1) }
        AndroidPublishedPerSecond = Get-FrameRate $lines 'FRAMES'
        WindowsPostedPerSecond = Get-FrameRate $lines 'WINDOW-FRAMES'
        DesktopChangesPerSecond = $desktopHz
        DesktopFresh8PerSecond = $freshHz
        SoftwareFallback = [bool]($lines -match '^VULKAN-WINDOW-UNAVAILABLE')
        AcquireIntervalMeanMs = if ($timing) { [math]::Round(($timing | Measure-Object Acquire -Average).Average,3) }
        PublishIntervalMeanMs = if ($timing) { [math]::Round(($timing | Measure-Object Publish -Average).Average,3) }
        Superseded = if ($timing) { ($timing | Measure-Object Dropped -Sum).Sum } else { $nativeSkipped }
        GuestReader = if ($null -ne $nativeFailures) { 'AImageReader' } elseif ($timing) { 'ImageReader' }
        NativeSubmitMeanMs = if ($asyncCount + $syncCount) { [math]::Round($submitCost / ($asyncCount + $syncCount),3) }
        AsyncReleaseFences = if ($null -ne $nativeFailures) { $asyncCount }
        SyncFallbackFrames = if ($null -ne $nativeFailures) { $syncCount }
        FailuresSinceLaunch = if ($null -ne $nativeFailures) { $nativeFailures } elseif ($timing) { @($timing)[-1].Errors }
        AndroidStats = @($stats | Where-Object {$_ -match '^Total frames rendered:|^Janky frames:|^95th percentile:|^95th gpu percentile:'} | Select-Object -First 4)
        Artifacts = $Directory
    }
}
if ($Analyze) { Read-DisplayResult (Get-Item -LiteralPath $Analyze).FullName; return }
$adb = Join-Path $Root 'Platform-Tools\adb.exe'
$guest = @('-P','15037','-s','127.0.0.1:15555')
$pkg = 'net.gsantner.markor'
$doc = '/sdcard/Documents/WSA-Vulkan-Scroll-Test/scroll-check.md'
$sampler = if($DesktopSampler){$DesktopSampler}
    elseif(Test-Path -LiteralPath "$Root\Validation\Dma-Swiotlb\MeasureDesktop.exe") {
        Join-Path $Root 'Validation\Dma-Swiotlb\MeasureDesktop.exe'
    }
    elseif(Test-Path -LiteralPath "$Root\Validation\ZeroCopy-Producer\MeasureDesktop.exe") {
        Join-Path $Root 'Validation\ZeroCopy-Producer\MeasureDesktop.exe'
    } else {Join-Path $Root 'Validation\Vulkan-Scheduling\MeasureDesktop.exe'}
if (!((& $adb -P 15037 devices) -match '^127\.0\.0\.1:15555\s+device$')) {
    throw 'No connected WSA guest. No launch was attempted.'
}
$viewer = Get-Process WsaDirectWindow -ErrorAction SilentlyContinue | Where-Object MainWindowTitle -eq 'Markor' | Select-Object -First 1
if (!$viewer) { throw 'Markor is not open.' }
# A compiled client logs under LocalAppData. Its file name contains the
# launcher PID, not the viewer PID. Match the viewer named in the file.
if ($viewer.Path -eq (Join-Path $Root 'DirectWindow\WsaDirectWindow.exe')) {
    $log = Get-ChildItem "$Root\AppRuns" -Filter '*net.gsantner.markor.direct.txt' | Sort-Object LastWriteTime -Descending | Select-Object -First 1
} else {
    $log = Get-ChildItem "$env:LOCALAPPDATA\WSA\AppRuns" -Filter '*.log' |
        Where-Object { $_.CreationTimeUtc -ge $viewer.StartTime.ToUniversalTime().AddSeconds(-5) } |
        Sort-Object CreationTimeUtc -Descending | Where-Object {
            (Get-Content -LiteralPath $_.FullName -First 1) -eq "VIEWER-PID $($viewer.Id)"
        } | Select-Object -First 1
}
if (!$log) { throw 'No launch log for this Markor viewer.' }
$ready = Select-String -LiteralPath $log.FullName -Pattern '^READY (\d+) ' | Select-Object -First 1
$child = Select-String -LiteralPath $log.FullName -Pattern '^VULKAN-WINDOW ([A-F0-9]+)' | Select-Object -First 1
if (!$ready -or !$child -or (Select-String -LiteralPath $log.FullName -SimpleMatch 'VULKAN-WINDOW-UNAVAILABLE' -Quiet)) {
    throw 'Markor has no active native Vulkan surface.'
}
$id = [int]$ready.Matches[0].Groups[1].Value
$handle = [IntPtr][Convert]::ToInt64($child.Matches[0].Groups[1].Value,16)
if (!('WsaMeasureWindow' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class WsaMeasureWindow {
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern IntPtr GetAncestor(IntPtr window, uint flag);
    [DllImport("user32.dll", EntryPoint="GetWindowLongW")] public static extern int GetWindowLong(IntPtr hwnd, int index);
    [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr window);
    [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr window, out Rect value);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr window, out Rect value);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr window,IntPtr after,int x,int y,int w,int h,uint flags);
    [DllImport("user32.dll")] private static extern bool PostMessage(IntPtr window,uint msg,IntPtr buttons,IntPtr position);
    [DllImport("winmm.dll")] private static extern uint timeBeginPeriod(uint period);
    [DllImport("winmm.dll")] private static extern uint timeEndPeriod(uint period);
    [DllImport("kernel32.dll", ExactSpelling=true)] private static extern IntPtr CreateWaitableTimerExW(IntPtr sa, IntPtr name, uint flags, uint access);
    [DllImport("kernel32.dll")] private static extern bool SetWaitableTimer(IntPtr timer, ref long due, int period, IntPtr callback, IntPtr arg, bool resume);
    [DllImport("kernel32.dll")] private static extern uint WaitForSingleObject(IntPtr handle, uint timeout);
    [DllImport("kernel32.dll")] private static extern bool CloseHandle(IntPtr handle);
    // Attribute the input to the same native child that owns the Vulkan surface.
    // No global pointer movement or foreground activation is needed.
    private static void Send(IntPtr child,IntPtr parent,uint msg,int x,int y) {
        if (GetAncestor(child,2)!=parent || !PostMessage(child,msg,new IntPtr(msg==0x202?0:1),new IntPtr((y<<16)|x)))
            throw new InvalidOperationException("The test window changed or closed.");
    }
    public static int Drag(IntPtr child,IntPtr parent,int x,int from,int to,int seconds) {
        int sent=0, lastY=from;
        // A background PowerShell host can sleep for 15.6 ms even after
        // timeBeginPeriod(1). Schedule each event against the original clock.
        IntPtr precise=CreateWaitableTimerExW(IntPtr.Zero,IntPtr.Zero,2,0x00100002);
        bool active=false, timer=precise==IntPtr.Zero && timeBeginPeriod(1)==0;
        try {
            Send(child,parent,0x201,x,from);
            active=true;
            var watch=System.Diagnostics.Stopwatch.StartNew();
            int last=0;
            while (true) {
                double t=watch.Elapsed.TotalSeconds;
                if (t>=seconds) break;
                int tick=(int)(t*120);
                if (tick==last) {
                    double remaining=(last+1)/120.0-t;
                    if (precise!=IntPtr.Zero && remaining>0.00025) {
                        long due=-(long)((remaining-0.00015)*10000000.0);
                        if (!SetWaitableTimer(precise,ref due,0,IntPtr.Zero,IntPtr.Zero,false) ||
                            WaitForSingleObject(precise,100)!=0)
                            throw new InvalidOperationException("The high-resolution input timer failed.");
                    } else if (precise==IntPtr.Zero && remaining>0.002) {
                        System.Threading.Thread.Sleep(1);
                    } else {
                        System.Threading.Thread.SpinWait(32);
                    }
                    continue;
                }
                last=tick;
                // A single drag reverses direction every half-second. Never
                // flood the input queue with late events after a scheduling gap.
                double f=1.0-Math.Abs((t%1.0)*2.0-1.0);
                lastY=from+(int)Math.Round(f*(to-from));
                Send(child,parent,0x200,x,lastY);
                ++sent;
            }
            return sent;
        } finally {
            if (precise!=IntPtr.Zero) CloseHandle(precise);
            if (timer) timeEndPeriod(1);
            if (active && GetAncestor(child,2)==parent) Send(child,parent,0x202,x,lastY);
        }
    }
}
'@
}
$top = $viewer.MainWindowHandle
if ($id -lt 1 -or [WsaMeasureWindow]::GetAncestor($handle,2) -ne $top -or [WsaMeasureWindow]::IsIconic($top)) {
    throw 'The active display and Markor window do not match or the window is minimized.'
}
& $adb @guest shell test -s $doc
if ($LASTEXITCODE) { throw 'Existing guest test document not found.' }
if (!$SkipDesktop -and !(Test-Path -LiteralPath $sampler)) {throw 'DXGI sampler missing. Compile MeasureDesktop.cpp or use -SkipDesktop.'}
$out = Join-Path $Root ('Validation\Markor-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -Path $out -ItemType Directory | Out-Null
$prior = [WsaMeasureWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
$original = New-Object WsaMeasureWindow+Rect
$current = New-Object WsaMeasureWindow+Rect
$inner = New-Object WsaMeasureWindow+Rect
$restore = $false
$recording = $null
$unpin = $false
try {
    $restore = [WsaMeasureWindow]::GetWindowRect($top,[ref]$original)
    if (!$restore) { throw 'Could not read the window rectangle.' }
    if ($KeepVisible -and !$SkipDesktop -and !([WsaMeasureWindow]::GetWindowLong($top,-20) -band 8)) {
        $unpin = [WsaMeasureWindow]::SetWindowPos($top,[IntPtr](-1),0,0,0,0,0x13)
        if (!$unpin) { throw 'Unable to keep the test window visible.' }
    }
    for ($i=0; $i -lt 5; ++$i) {
        if (![WsaMeasureWindow]::GetWindowRect($top,[ref]$current) -or
            ![WsaMeasureWindow]::GetClientRect($handle,[ref]$inner)) { throw 'Could not read the native client rectangle.' }
        if ($inner.Right -eq $Width -and $inner.Bottom -eq $Height) { break }
        $outerW = $current.Right - $current.Left + $Width - $inner.Right
        $outerH = $current.Bottom - $current.Top + $Height - $inner.Bottom
        if (![WsaMeasureWindow]::SetWindowPos($top,[IntPtr]::Zero,15,15,$outerW,$outerH,0x14)) { throw 'Resize failed.' }
        Start-Sleep -Milliseconds 150
    }
    if ($inner.Right -ne $Width -or $inner.Bottom -ne $Height) { throw 'Physical client dimensions do not match.' }
    $limit = (Get-Date).AddSeconds(6)
    do {
        Start-Sleep -Milliseconds 250
        $size = Select-String -LiteralPath $log.FullName -Pattern '^(?:INITIAL-)?SIZE \d+ \d+' | Select-Object -Last 1
        if ($size -and ($size.Line -replace '^INITIAL-','') -eq "SIZE $Width $Height") { break }
    } while ((Get-Date) -lt $limit)
    if (!$size -or ($size.Line -replace '^INITIAL-','') -ne "SIZE $Width $Height") { throw 'Android did not acknowledge the display size.' }
    $mode = & $adb @guest shell cmd display get-active-mode $id
    $mode | Set-Content -LiteralPath "$out\mode.txt"
    if (!($mode -match ("Resolution: {0}x{1}\b" -f $Width,$Height))) { throw 'Android display mode mismatch.' }
    $opened = & $adb @guest shell am start -W --activity-single-top --display $id -n "$pkg/.activity.DocumentActivity" -a android.intent.action.VIEW -t text/markdown -d "file://$doc"
    $opened | Set-Content -LiteralPath "$out\activity.txt"
    if ($LASTEXITCODE -or !($opened -match '^Status: ok')) { throw 'Could not launch Markor scroll activity.' }
    Start-Sleep -Milliseconds 800
    & $adb @guest shell dumpsys gfxinfo $pkg reset | Out-Null
    $x = [int]($Width * 0.48); $bottom = [int]($Height * 0.72); $startY = [int]($Height * 0.28)
    $offset = @(Get-Content -LiteralPath $log.FullName).Count
    if (!$SkipDesktop) {
        if (!(New-Object -ComObject WScript.Shell).AppActivate($viewer.Id)) { throw 'Could not activate the Markor test window.' }
        $capture = @{
            FilePath=$sampler; ArgumentList=@($handle.ToInt64().ToString('X'),$Seconds)
            PassThru=$true; WindowStyle='Hidden'
            RedirectStandardOutput="$out\desktop.csv"; RedirectStandardError="$out\desktop.err"
        }
        $recording = Start-Process @capture
    }
    if ($WindowInput) {
        if ($Continuous) { throw 'Choose one input source.' }
        $sent = [WsaMeasureWindow]::Drag($handle,$top,$x,$bottom,$startY,$Seconds+1)
        "Window drag, $sent motion messages in $($Seconds+1)s" | Set-Content -LiteralPath "$out\scroll.txt"
    } elseif ($Continuous) {
        # Fewer process starts and no intentional pauses between long strokes.
        $cycles = [int][math]::Ceiling(($Seconds+1)/3)
        $swipes = 'for n in ' + ((1..$cycles) -join ' ') + '; do input touchscreen -d ' + $id +
            " swipe $x $bottom $x $startY 1500; input touchscreen -d $id swipe $x $startY $x $bottom 1500; done"
        '1500ms strokes, no added pause' | Set-Content -LiteralPath "$out\scroll.txt"
    } else {
        $swipes = 'for n in ' + ((1..($Seconds+1)) -join ' ') + '; do input touchscreen -d ' + $id +
            " swipe $x $bottom $x $startY 420; sleep 0.10; input touchscreen -d $id swipe $x $startY $x $bottom 420; sleep 0.10; done"
        '420ms strokes, 100ms pauses' | Set-Content -LiteralPath "$out\scroll.txt"
    }
    if (!$WindowInput) {
        & $adb @guest shell $swipes
        if ($LASTEXITCODE) { throw 'Guest scrolling failed.' }
    }
    if ($recording -and (!$recording.WaitForExit(6000) -or $recording.ExitCode)) { throw "Desktop sampling failed. See $out\desktop.err." }
    Get-Content -LiteralPath $log.FullName | Select-Object -Skip $offset | Set-Content -LiteralPath "$out\window.txt"
    & $adb @guest shell dumpsys gfxinfo $pkg framestats | Set-Content -LiteralPath "$out\frames.txt"
    $result = Read-DisplayResult $out
    $result | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$out\summary.json" -Encoding UTF8
    $result
} finally {
    if ($recording) {
        if (!$recording.HasExited) { $recording.Kill() }
        $recording.Dispose()
    }
    if ($restore -and !$viewer.HasExited -and [WsaMeasureWindow]::GetAncestor($handle,2) -eq $top) {
        [void][WsaMeasureWindow]::SetWindowPos($top,[IntPtr]::Zero,$original.Left,$original.Top,
            ($original.Right-$original.Left),($original.Bottom-$original.Top),0x14)
    }
    if ($unpin -and !$viewer.HasExited -and [WsaMeasureWindow]::GetAncestor($handle,2) -eq $top) {
        [void][WsaMeasureWindow]::SetWindowPos($top,[IntPtr](-2),0,0,0,0,0x13)
    }
    [void][WsaMeasureWindow]::SetThreadDpiAwarenessContext($prior)
}
