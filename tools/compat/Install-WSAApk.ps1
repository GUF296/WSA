# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Apk,
    [ValidateRange(1024,65535)][int] $AdbPort = 15555,
    [switch] $Replace,
    [switch] $ValidateOnly
)

$ErrorActionPreference = 'Stop'
$file = Get-Item -LiteralPath $Apk
if ($file -isnot [IO.FileInfo] -or $file.Extension -ne '.apk') { throw 'Select an Android .apk file.' }
$pkg = Get-AppxPackage -Name 'MicrosoftCorporationII.WindowsSubsystemForAndroid'
$scan = $true
if ($pkg -and $pkg.SignatureKind -eq 'Store') {
    $settings = [Windows.Management.Core.ApplicationDataManager, Windows.Management.Core, ContentType=WindowsRuntime]::CreateForPackageFamily(
        $pkg.PackageFamilyName)
    $enforced = $settings.LocalSettings.Values['PackageVerificationEnforced']
    if ($enforced -is [bool]) { $scan = $enforced }
}

$lock = [IO.File]::Open($file.FullName,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::Read)
try {
    if ($scan) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class AndroidPackageScan
{
    [DllImport("amsi.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
    private static extern int AmsiInitialize(string appName, out IntPtr context);
    [DllImport("amsi.dll", ExactSpelling=true)]
    private static extern void AmsiUninitialize(IntPtr context);
    [DllImport("amsi.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
    private static extern int AmsiScanBuffer(IntPtr context, byte[] buffer, uint size,
        string name, IntPtr session, out uint verdict);

    public static uint Scan(string path, byte[] contents)
    {
        IntPtr context;
        Marshal.ThrowExceptionForHR(AmsiInitialize("WSA on Gunyah", out context));
        try {
            uint verdict;
            Marshal.ThrowExceptionForHR(AmsiScanBuffer(context, contents, (uint)contents.Length,
                path, IntPtr.Zero, out verdict));
            return verdict;
        } finally {
            AmsiUninitialize(context);
        }
    }
}
'@
        $verdict = [AndroidPackageScan]::Scan($file.FullName,[IO.File]::ReadAllBytes($file.FullName))
        if ($verdict -ge 32768 -or ($verdict -ge 16384 -and $verdict -le 20479)) {
            throw "Windows package verification blocked $($file.Name) (AMSI verdict $verdict)."
        }
        Write-Output "Windows package verification completed for $($file.Name) (AMSI verdict $verdict)."
    } else {
        Write-Output 'Package verification is off in SettingsApp.'
    }
    if ($ValidateOnly) { return }
    $adb = Join-Path $PSScriptRoot 'Platform-Tools\adb.exe'
    $target = "127.0.0.1:$AdbPort"
    if ((& $adb -P 15037 -s $target shell getprop sys.boot_completed) -ne '1') {
        throw 'The Gunyah Android guest is not ready.'
    }
    $install = @('-P','15037','-s',$target,'install')
    if ($Replace) { $install += '-r' }
    & $adb @install $file.FullName
    if ($LASTEXITCODE) { throw 'Android declined the APK installation.' }
} finally {
    $lock.Dispose()
}
