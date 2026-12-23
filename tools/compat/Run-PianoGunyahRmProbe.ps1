# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [string] $ResultPath = (Join-Path $PSScriptRoot 'Rm-Probe-Live.json'),
    [switch] $Lifecycle,
    [string] $GuestPacket,
    [string] $Disk,
    [switch] $DiskReadOnly,
    [switch] $VerifyGpuArena,
    [switch] $VerifyGpu3d,
    [string] $RendererDirectory,
    [switch] $UpstreamRenderer
)

$ErrorActionPreference = 'Stop'

function Get-PianoSha256([string] $Path) {
    $algorithm = [Security.Cryptography.SHA256]::Create()
    try {
        $stream = [IO.File]::OpenRead($Path)
        try {
            return ([BitConverter]::ToString($algorithm.ComputeHash($stream))).Replace('-', '')
        } finally {
            $stream.Dispose()
        }
    } finally {
        $algorithm.Dispose()
    }
}

if ($Lifecycle -and $GuestPacket) { throw 'Choose one operation.' }
if ($GuestPacket) {
    $packetFile = Get-Item -LiteralPath $GuestPacket
    if ($packetFile.Length -lt 64 -or $packetFile.Length -gt 64MB) {
        throw 'Unexpected Guest packet size.'
    }
    if ($packetFile.Extension -eq '.json') {
        $guestBytes = & (Join-Path $PSScriptRoot 'Read-WSABootPacket.ps1') -Path $packetFile.FullName
    } else {
        $guestBytes = [IO.File]::ReadAllBytes($packetFile.FullName)
    }
    if ($guestBytes.Length -lt 64 -or $guestBytes.Length -gt 64MB -or
        ($guestBytes.Length -gt 48MB -and [BitConverter]::ToUInt32($guestBytes, 12) -ne 3)) {
        throw 'Unexpected Guest packet size or type.'
    }
}
if ($Disk -and !$GuestPacket -or $DiskReadOnly -and !$Disk) { throw 'Specify a Guest packet and its disk.' }
if (($VerifyGpuArena -or $RendererDirectory) -and
    (!$GuestPacket -or ([BitConverter]::ToUInt32($guestBytes, 40) -band 4096) -eq 0)) {
    throw 'GPU arena verification requires an arena-enabled fixture packet.'
}
if ($VerifyGpuArena -and $RendererDirectory) { throw 'Choose a GPU validation mode.' }
if ($VerifyGpu3d -and !$RendererDirectory) { throw 'The GPU 3D fixture requires the host renderer directory.' }
if ($UpstreamRenderer -and !$RendererDirectory) { throw 'Specify the upstream renderer directory.' }
if ($RendererDirectory) {
    $renderer = Join-Path (Get-Item -LiteralPath $RendererDirectory).FullName 'gfxstream_backend.dll'
    if (!$UpstreamRenderer -and
        (Get-PianoSha256 $renderer) -ne '5FBF290BCCAF0C75E541E3A36C57E25EA0AED4BDBDB2C20D713E8E0FD8951FF1') {
        throw 'The GPU test requires the original WSA 2407.40000.4.0 ARM64 renderer.'
    }
    Add-Type -Path @((Join-Path $PSScriptRoot 'WsaGfxstream.cs'), (Join-Path $PSScriptRoot 'WsaGfxstreamBridge.cs'),
                     (Join-Path $PSScriptRoot 'WsaDirectFrame.cs'), (Join-Path $PSScriptRoot 'WsaDisplayPresenter.cs'))
    $worker = [WsaGraphicsProbe].GetMethod('ServeGuest')
}
if ($GuestPacket) {
    $block = ([BitConverter]::ToUInt32($guestBytes, 40) -band 4) -ne 0
    if ($block -ne [bool]$Disk) { throw 'Supply a disk exactly when the Guest packet describes VirtIO block.' }
    if ($Disk) {
        $image = Get-Item -LiteralPath $Disk
        if ($image -isnot [IO.FileInfo] -or $image.FullName -notmatch '^[A-Za-z]:\\' -or
            $image.Extension -ne '.raw' -or
            ($image.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'Select a local .raw virtual disk file.'
        }
        if ([IO.DriveInfo]::new($image.FullName.Substring(0, 3)).DriveType -ne [IO.DriveType]::Fixed) {
            throw 'The virtual disk file must reside on a fixed local drive.'
        }
        $Disk = $image.FullName
    }
}
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run from an elevated ARM64 PowerShell.'
}

$plan = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'Build.json') -Raw | ConvertFrom-Json
if ($plan.Image -notin @('PianoGunyahRmProbe.sys', 'PianoGunyahRmProbeLive.sys', 'PianoGunyahRmProbeGpu.sys')) {
    throw 'Unrecognized test driver identity.'
}
$service = [IO.Path]::GetFileNameWithoutExtension($plan.Image)
$source = Join-Path $PSScriptRoot $plan.Image
$destination = Join-Path ([Environment]::SystemDirectory) "drivers\$($plan.Image)"
if ((Get-PianoSha256 $source) -ne $plan.SignedDriverSha256) {
    throw 'Driver SHA-256 does not match the build record.'
}
$signature = Get-AuthenticodeSignature -LiteralPath $source
if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Thumbprint -ne
    '21825779F2BBA5E670C1F13D4778A43926D34405') {
    throw 'Driver signature does not match the trusted local test signer.'
}
$registry = "HKLM:\SYSTEM\CurrentControlSet\Services\$service"
$imagePath = "\SystemRoot\System32\drivers\$($plan.Image)"

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

public static class PianoGunyahClient {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr attrs,
                                                     uint creation, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint size,
                                                [Out] byte[] output, uint capacity, out uint read, IntPtr ol);
    [DllImport("kernel32.dll", EntryPoint = "DeviceIoControl", SetLastError = true)]
    private static extern bool GuestIoControl(SafeFileHandle file, uint code, [In] byte[] input, uint size,
                                               [Out] byte[] output, uint capacity, out uint read, IntPtr ol);
    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool ReadProcessMemory(IntPtr process, IntPtr address, out int value,
                                                  UIntPtr size, out UIntPtr read);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteProcessMemory(IntPtr process, IntPtr address, ref int value,
                                                   UIntPtr size, out UIntPtr written);
    public static byte[] RunGuest(string device, byte[] packet, string disk, bool diskReadOnly) {
        using (var backing = String.IsNullOrEmpty(disk) ? null : new FileStream(disk, FileMode.Open,
                diskReadOnly ? FileAccess.Read : FileAccess.ReadWrite, FileShare.None))
        using (var file = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open Guest probe");
            if (backing != null) {
                if (diskReadOnly) packet[40] |= 8;
                long handle = backing.SafeFileHandle.DangerousGetHandle().ToInt64();
                Buffer.BlockCopy(BitConverter.GetBytes(handle), 0, packet, 56, 8);
            }
            var result = new byte[34208];
            uint size;
            if (!GuestIoControl(file, 0x226008, packet, (uint)packet.Length, result, (uint)result.Length, out size, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Run Guest");
            if (size != result.Length || BitConverter.ToUInt32(result, 0) != 1 ||
                BitConverter.ToUInt32(result, 4) != result.Length)
                throw new InvalidOperationException("Invalid kernel Guest response.");
            return result;
        }
    }
    public static byte[] RunGpuGuest(string device, byte[] packet, string disk, bool diskReadOnly,
                                     MethodInfo worker, string renderer) {
        using (var control = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (control.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open GPU arena probe");
            var guest = Task.Run(() => RunGuest(device, packet, disk, diskReadOnly));
            var wait = Stopwatch.StartNew();
            var window = new byte[24];
            uint read;
            bool passed = false;
            while (!guest.IsCompleted && wait.ElapsedMilliseconds < 90000) {
                if (DeviceIoControl(control, 0x226040, IntPtr.Zero, 0, window, (uint)window.Length, out read, IntPtr.Zero)) {
                    try {
                        int size = BitConverter.ToInt32(window, 16);
                        var arena = new IntPtr(BitConverter.ToInt64(window, 0));
                        int expectedSize = (packet[41] & 0x20) != 0 ? 64 * 1024 * 1024 : 16 * 1024 * 1024;
                        if (worker != null && read == window.Length && arena != IntPtr.Zero && size == expectedSize) {
                            try {
                                worker.Invoke(null, new object[] { control, arena, size, renderer });
                            } catch (TargetInvocationException error) {
                                Console.Error.WriteLine(error.InnerException ?? error);
                            }
                        } else if (worker == null && read == window.Length && arena != IntPtr.Zero &&
                                   size == 16 * 1024 * 1024 && BitConverter.ToUInt64(window, 8) == 0x89000000UL) {
                            IntPtr process = GetCurrentProcess();
                            var word = new UIntPtr(4);
                            int value = 0x47505531;
                            UIntPtr copied;
                            if (WriteProcessMemory(process, arena, ref value, word, out copied)) {
                                while (!guest.IsCompleted && wait.ElapsedMilliseconds < 6000) {
                                    if (!ReadProcessMemory(process, IntPtr.Add(arena, size - 4), out value, word, out copied))
                                        break;
                                    if (value == 0x47505532) {
                                        value = 0x47505533;
                                        passed = WriteProcessMemory(process, IntPtr.Add(arena, 4), ref value, word, out copied);
                                        break;
                                    }
                                    Thread.Sleep(5);
                                }
                            }
                        }
                    } finally {
                        DeviceIoControl(control, 0x226044, IntPtr.Zero, 0, null, 0, out read, IntPtr.Zero);
                    }
                    break;
                }
                Thread.Sleep(5);
            }
            byte[] result = guest.GetAwaiter().GetResult();
            // Preserve the driver's failure record, even when the exchange fails.
            if (passed)
                Console.WriteLine("GPU arena shares the same 16 MiB of pages with the guest.");
            return result;
        }
    }
    public static byte[] Probe(string device, bool lifecycle) {
        using (var file = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open kernel probe");
            var result = new byte[128];
            uint size;
            if (!DeviceIoControl(file, lifecycle ? 0x226004u : 0x226000u, IntPtr.Zero, 0, result, (uint)result.Length, out size, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Query RM");
            if (size != result.Length || BitConverter.ToUInt32(result, 0) != 2 ||
                BitConverter.ToUInt32(result, 4) != result.Length)
                throw new InvalidOperationException("Invalid kernel probe response size or version.");
            return result;
        }
    }
}
'@

$report = [ordered]@{
    StartedAt = (Get-Date).ToString('o')
    DriverSha256 = $plan.SignedDriverSha256
    Staged = $false
    ServiceCreated = $false
    ServiceReused = $false
    ServiceStarted = $false
    Probe = $null
    GuestSubmitted = $false
    Guest = $null
    Error = $null
    CleanupErrors = @()
}
function Save-Result {
    $report | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $ResultPath -Encoding UTF8
}
function Invoke-ServiceCommand([string[]] $Arguments) {
    $details = & sc.exe @Arguments 2>&1
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        throw "sc $($Arguments[0]) exited with $code. $($details -join ' ')"
    }
}

$queueLock = [Threading.Mutex]::new($false, 'Global\PianoGunyahRmTestQueue')
$queueHeld = $false
Save-Result
try {
    try { $queueHeld = $queueLock.WaitOne(0) }
    catch [Threading.AbandonedMutexException] {
        $queueHeld = $true
        throw 'An earlier probe ended while using the RM queue.'
    }
    if (!$queueHeld) { throw 'Another probe is using the RM queue.' }

    # Windows can leave the demand-start service registered after a host restart.
    # Reuse it only if SCM has unloaded it and its configuration and binary match.
    $previous = Get-Service -Name $service -ErrorAction SilentlyContinue
    if ($previous) {
        try {
            $config = Get-ItemProperty -LiteralPath $registry
            if ($previous.Status -ne 'Stopped' -or $config.Type -ne 1 -or $config.Start -ne 3 -or
                $config.ImagePath -ne $imagePath) {
                throw "Existing service $service is active or uses a different configuration."
            }
        } finally { $previous.Dispose() }
    }
    if (!(Test-Path -LiteralPath $destination)) {
        [IO.File]::Copy($source, $destination, $false)
        $report.Staged = $true
    }
    if ((Get-PianoSha256 $destination) -ne $plan.SignedDriverSha256) {
        throw 'Protected driver copy does not match the checked binary.'
    }
    $report.Staged = $true
    if ($previous) {
        $report.ServiceReused = $true
    } else {
        Invoke-ServiceCommand -Arguments @('create', $service, 'type=', 'kernel', 'start=', 'demand',
                                           'binPath=', $imagePath)
        $report.ServiceCreated = $true
    }
    Save-Result
    Invoke-ServiceCommand -Arguments @('start', $service)
    $report.ServiceStarted = $true
    Save-Result

    if ($GuestPacket) {
        $report.GuestSubmitted = $true
        Save-Result
        $bytes = if ($VerifyGpuArena -or $RendererDirectory) {
            [PianoGunyahClient]::RunGpuGuest($service, $guestBytes, $Disk, [bool]$DiskReadOnly, $worker, $renderer)
        } else {
            [PianoGunyahClient]::RunGuest($service, $guestBytes, $Disk, [bool]$DiskReadOnly)
        }
        function GuestU32([int] $Offset) { [BitConverter]::ToUInt32($bytes, $Offset) }
        function GuestHex64([int] $Offset) { '0x{0:X16}' -f [BitConverter]::ToUInt64($bytes, $Offset) }
        $stageNames = @('Unset','Verify','Allocate memory','Open RM','Allocate VMID','SCM assign',
                        'Share memory','Configure VM','Init VM','Wait ready','Resources',
                        'Boot context','Start VM','Run vCPU','Stop VM','Reset VM',
                        'Reclaim memory','SCM restore','Free VMID','Done')
        $trace = @(for ($i = 0; $i -lt (GuestU32 60); $i++) {
            $offset = 96 + 24 * $i
            [ordered]@{
                Stage = $stageNames[(GuestU32 $offset)]
                Operation = '0x{0:X8}' -f (GuestU32 ($offset + 4))
                NtStatus = '0x{0:X8}' -f (GuestU32 ($offset + 8))
                RmError = '0x{0:X8}' -f (GuestU32 ($offset + 12))
                Detail = GuestHex64 ($offset + 16)
            }
        })
        $console = [Text.Encoding]::UTF8.GetString($bytes, 1440, (GuestU32 52))
        if ($console) {
            $serialPath = [IO.Path]::ChangeExtension($ResultPath, 'serial.txt')
            [IO.File]::WriteAllText($serialPath, $console)
        }
        $report.Guest = [ordered]@{
            Stage = $stageNames[(GuestU32 8)]
            NtStatus = '0x{0:X8}' -f (GuestU32 12)
            CleanupNtStatus = '0x{0:X8}' -f (GuestU32 16)
            Quarantined = [bool](GuestU32 20)
            HostVmid = GuestU32 24
            Vmid = GuestU32 28
            MemoryBytes = if ((GuestU32 36) -and ([BitConverter]::ToUInt32($guestBytes, 40) -band 512)) {
                4GB
            } elseif ((GuestU32 36) -and ([BitConverter]::ToUInt32($guestBytes, 40) -band 16384)) {
                [int64](GuestU32 32) * 1MB
            } else { GuestU32 32 }
            Extents = GuestU32 36
            Parcel = '0x{0:X8}' -f (GuestU32 40)
            VmStatus = GuestU32 44
            RunCalls = GuestU32 48
            SecondaryRunCalls = GuestU32 88
            CpuCount = GuestU32 92
            ConsoleBytes = GuestU32 52
            CommandBytesSent = GuestU32 56
            LastRunStatus = GuestHex64 64
            LastRunState = GuestHex64 72
            FaultAddress = GuestHex64 80
            Trace = $trace
            Console = $console
        }
        if ($VerifyGpuArena -and $console -notmatch 'PIANO_GPU_ARENA_ROUNDTRIP_OK') {
            $report.Error = 'The guest did not confirm a GPU arena round trip.'
        }
        if ($VerifyGpu3d -and $console -notmatch 'PIANO_GPU_3D_OK') {
            $report.Error = 'The guest did not complete the gfxstream command and fence test.'
        }
    } else {
        $bytes = [PianoGunyahClient]::Probe($service, [bool]$Lifecycle)
        function U32([int] $Offset) { [BitConverter]::ToUInt32($bytes, $Offset) }
        function Hex64([int] $Offset) { '0x{0:X16}' -f [BitConverter]::ToUInt64($bytes, $Offset) }
        $stage = U32 8
        $stages = @('Unset', 'Read PGHY', 'Check EL', 'Gunyah UID', 'Gunyah API',
                    'Queue send', 'Queue receive', 'RM reply', 'Complete')
        if ($stage -lt 1 -or $stage -ge $stages.Count) { throw 'Invalid probe stage.' }
        $report.Probe = [ordered]@{
            Stage = $stages[$stage]
            NtStatus = '0x{0:X8}' -f (U32 12)
            EntryEl = U32 16
            Sequence = U32 20
            SendAttempts = U32 24
            ReceiveAttempts = U32 28
            TxCapability = Hex64 32
            RxCapability = Hex64 40
            SendResult = Hex64 48
            ReceiveResult = Hex64 56
            GunyahApi = Hex64 64
            RmError = U32 72
            Vmid = U32 76
            NotificationPackets = U32 80
            OtherPackets = U32 84
            ReplyLength = U32 88
            LifecycleRequested = [bool](U32 96)
            GuestVmid = U32 100
            AllocateNtStatus = '0x{0:X8}' -f (U32 104)
            AllocateRmError = U32 108
            AllocateReplyLength = U32 112
            ReleaseNtStatus = '0x{0:X8}' -f (U32 116)
            ReleaseRmError = U32 120
            ReleaseReplyLength = U32 124
        }
    }
    Save-Result
} catch {
    $report.Error = $_.Exception.Message
} finally {
    $unloaded = !$report.ServiceStarted
    $holdGuest = $report.GuestSubmitted -and (!$report.Guest -or $report.Guest.Quarantined)
    if ($report.ServiceStarted -and !$holdGuest) {
        try {
            Invoke-ServiceCommand -Arguments @('stop', $service)
            $unloaded = $true
        } catch {
            $report.CleanupErrors += $_.Exception.Message
        }
    }
    if (($report.ServiceCreated -or $report.ServiceReused) -and $unloaded) {
        try { Invoke-ServiceCommand -Arguments @('delete', $service) }
        catch { $report.CleanupErrors += $_.Exception.Message }
    }
    if ($report.Staged -and $unloaded) {
        try { Remove-Item -LiteralPath $destination }
        catch { $report.CleanupErrors += $_.Exception.Message }
    }
    try {
        $report.FinishedAt = (Get-Date).ToString('o')
        Save-Result
    } finally {
        if ($queueHeld) { $queueLock.ReleaseMutex() }
        $queueLock.Dispose()
    }
}

$report | ConvertTo-Json -Depth 6
if ($GuestPacket) {
    if ($report.Error -or $report.CleanupErrors.Count -or $report.Guest.NtStatus -ne '0x00000000' -or
        $report.Guest.CleanupNtStatus -ne '0x00000000') { exit 1 }
} elseif ($report.Error -or $report.CleanupErrors.Count -or $report.Probe.NtStatus -ne '0x00000000') {
    exit 1
}
