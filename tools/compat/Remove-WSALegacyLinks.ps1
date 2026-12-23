# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory)][string] $BackupDirectory)

$ErrorActionPreference = 'Stop'
$registered = 'HKCU:\Software\RegisteredApplications'
$capabilityKey = 'HKCU:\Software\GunyahWsa\Capabilities\URLAssociations'
$progId = 'GunyahWsa.Protocol'
$handler = "HKCU:\Software\Classes\$progId"
$runtimeFile = Join-Path $env:USERPROFILE '.wsa-gunyah\Runtime.txt'
$runtime = (Get-Content -LiteralPath $runtimeFile -Raw).Trim()
$command = Get-ItemPropertyValue -LiteralPath "$handler\shell\open\command" -Name '(default)' -ErrorAction SilentlyContinue
$capability = Get-ItemPropertyValue -LiteralPath $capabilityKey -Name 'wsa' -ErrorAction SilentlyContinue
$registeredPath = Get-ItemPropertyValue -LiteralPath $registered -Name 'WSA on Gunyah' -ErrorAction SilentlyContinue
if ($capability -ne $progId -or $registeredPath -ne 'Software\GunyahWsa\Capabilities' -or
    !$command -or !$command.Contains('"' + (Join-Path $runtime 'Open-WSAUri.ps1') + '"')) {
    return
}

$backup = (Get-Item -LiteralPath $BackupDirectory).FullName
& reg.exe export "HKCU\Software\Classes\$progId" (Join-Path $backup 'GunyahWsa.LegacyProtocol.reg') /y
if ($LASTEXITCODE) { throw 'Could not back up the old Gunyah protocol class.' }
& reg.exe export 'HKCU\Software\GunyahWsa\Capabilities' (Join-Path $backup 'GunyahWsa.LegacyCapabilities.reg') /y
if ($LASTEXITCODE) { throw 'Could not back up the old Gunyah capability.' }
@"
Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\Software\RegisteredApplications]
"WSA on Gunyah"="Software\\GunyahWsa\\Capabilities"
"@ | Set-Content -LiteralPath (Join-Path $backup 'GunyahWsa.LegacyApplication.reg') -Encoding Unicode

Remove-ItemProperty -LiteralPath $registered -Name 'WSA on Gunyah'
Remove-ItemProperty -LiteralPath $capabilityKey -Name wsa
Remove-Item -LiteralPath $handler -Recurse

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class WsaProtocolRegistration {
    [DllImport("shell32.dll")]
    private static extern void SHChangeNotify(uint eventId, uint flags, IntPtr item1, IntPtr item2);
    public static void Notify() {
        const uint associationChanged = 0x08000000;
        SHChangeNotify(associationChanged, 0, IntPtr.Zero, IntPtr.Zero);
    }
}
'@
[WsaProtocolRegistration]::Notify()
'Removed the old Gunyah PowerShell link handler.'
