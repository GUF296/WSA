# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([switch] $OpenDefaultApps)

$ErrorActionPreference = 'Stop'
$launcher = (Get-Item -LiteralPath (Join-Path $PSScriptRoot 'WsaLink.exe')).FullName
$name = 'WSA on Gunyah'
$progId = 'GunyahWsa.AppLink.1'
$capabilityPath = 'Software\GunyahWsa\Capabilities'
$registration = 'HKCU:\Software\RegisteredApplications'
$capabilities = "HKCU:\$capabilityPath"
$handler = "HKCU:\Software\Classes\$progId"
$command = "$handler\shell\open\command"
$openWith = 'HKCU:\Software\Classes\wsa\OpenWithProgids'

New-Item -Path $command,"$handler\DefaultIcon","$capabilities\URLAssociations",$openWith -Force | Out-Null
Set-Item -LiteralPath $handler -Value $name
Set-ItemProperty -LiteralPath $handler -Name 'URL Protocol' -Value ''
Set-ItemProperty -LiteralPath $handler -Name FriendlyTypeName -Value $name
Set-Item -LiteralPath "$handler\DefaultIcon" -Value ('"{0}",0' -f $launcher)
Set-Item -LiteralPath $command -Value ('"{0}" "%1"' -f $launcher)
Set-ItemProperty -LiteralPath $capabilities -Name ApplicationName -Value $name
Set-ItemProperty -LiteralPath $capabilities -Name ApplicationDescription -Value 'Open WSA links in the local Android virtual machine.'
Set-ItemProperty -LiteralPath $capabilities -Name ApplicationIcon -Value ('"{0}",0' -f $launcher)
Set-ItemProperty -LiteralPath "$capabilities\URLAssociations" -Name wsa -Value $progId
Set-ItemProperty -LiteralPath $registration -Name $name -Value $capabilityPath
Set-ItemProperty -LiteralPath $openWith -Name $progId -Value ''
if ($OpenDefaultApps) {
    Start-Process ('ms-settings:defaultapps?registeredAppUser={0}' -f [uri]::EscapeDataString($name))
}
