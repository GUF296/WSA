# SPDX-License-Identifier: BSD-2-Clause-Patent
# Runs in the existing elevated launcher. Read only the serial ring and the
# display status, so the diagnostic never activates a primary frame readback.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][Diagnostics.Process]$Runner,
    [Parameter(Mandatory)][string]$LogDirectory,
    [ValidateRange(1,600)][int]$Seconds=240
)
$ErrorActionPreference='Stop'
if (!('WsaProducerBoot' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class WsaProducerBoot {
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode,SetLastError=true)]
    static extern SafeFileHandle CreateFile(string name,uint access,uint share,IntPtr security,
                                              uint disposition,uint flags,IntPtr template);
    [DllImport("kernel32.dll",SetLastError=true)]
    static extern bool DeviceIoControl(SafeFileHandle f,uint code,IntPtr input,uint n,
                                        [Out]byte[] output,uint capacity,out uint received,IntPtr ol);
    public static byte[] Read(out uint active,out uint frame) {
        using(var f=CreateFile(@"\\.\PianoGunyahRmProbeGpu",0x80000000,3,IntPtr.Zero,3,0,IntPtr.Zero)){
            if(f.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
            var status=new byte[24];
            uint received;
            if(!DeviceIoControl(f,0x22600c,IntPtr.Zero,0,status,24,out received,IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            if(received!=24 || BitConverter.ToUInt32(status,0)!=1)
                throw new InvalidOperationException("Unknown guest display state");
            active=BitConverter.ToUInt32(status,4);
            frame=BitConverter.ToUInt32(status,16);
            if(active==0) return new byte[0];
            var serial=new byte[32768];
            if(!DeviceIoControl(f,0x226018,IntPtr.Zero,0,serial,(uint)serial.Length,out received,IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error());
            Array.Resize(ref serial,checked((int)received));
            return serial;
        }
    }
}
"@
}
$timer = [Diagnostics.Stopwatch]::StartNew()
$previous = ''
$lastSerial = ''
while ($timer.Elapsed.TotalSeconds -lt $Seconds -and !$Runner.WaitForExit(1500)) {
    try {
        [uint32]$active=0
        [uint32]$frame=0
        [byte[]]$serial=[WsaProducerBoot]::Read([ref]$active,[ref]$frame)
        $state="active=$active frame=$frame serial=$($serial.Length)"
        if ($serial.Length) {
            $text=[Text.Encoding]::UTF8.GetString($serial)
            if($text -cne $lastSerial) {
                [IO.File]::WriteAllBytes((Join-Path $LogDirectory 'Android.live-serial.txt'),$serial)
                $lastSerial=$text
            }
        }
    } catch { $state=$_.Exception.GetBaseException().Message }
    if ($state -ne $previous) {
        ('{0:O} {1}' -f [DateTime]::Now,$state) | Add-Content -LiteralPath (Join-Path $LogDirectory 'ProducerBoot.log') -Encoding UTF8
        $previous=$state
    }
}
