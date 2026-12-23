# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([switch] $PreferRepack)

$stock = Get-AppxPackage -Name 'MicrosoftCorporationII.WindowsSubsystemForAndroid'
if ($stock.PackageFamilyName -ne 'MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe' -or
    $stock.SignatureKind -ne 'Store') { $stock = $null }

$repack = Get-AppxPackage -Name 'GunyahWsa.Settings'
if ($repack.PackageFamilyName -ne 'GunyahWsa.Settings_bgk233ebtk6yp' -or $repack.SignatureKind -ne 'Developer') {
    $repack = $null
}

if ($PreferRepack -and $repack) { return $repack }
if ($stock) { return $stock }
return $repack
