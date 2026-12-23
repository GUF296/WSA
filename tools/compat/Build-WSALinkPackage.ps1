# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Output,
    [version] $Version = '1.0.4.0',
    [string] $KitBin = (Join-Path $env:TEMP 'PianoWdkCheck\c\bin\10.0.26100.0'),
    [switch] $Client
)

$ErrorActionPreference = 'Stop'
$makeAppx = Join-Path $KitBin 'arm64\makeappx.exe'
if (!(Test-Path -LiteralPath $makeAppx -PathType Leaf)) {
    $makeAppx = Join-Path $KitBin 'x86\makeappx.exe'
}
$signTool = Join-Path $KitBin 'arm64\signtool.exe'
$csc = Join-Path $env:WINDIR 'Microsoft.NET\FrameworkArm64\v4.0.30319\csc.exe'
$signer = '21825779F2BBA5E670C1F13D4778A43926D34405'
$certificate = Get-Item -LiteralPath "Cert:\CurrentUser\My\$signer"
$publisher = [Security.SecurityElement]::Escape($certificate.Subject)
$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
if (Test-Path -LiteralPath $destination) { throw "Output already exists: $destination" }

$identity = 'GunyahWsa.AppLinks'
$displayName = 'WSA on Gunyah'
$appId = 'AppLinks'
$executable = 'WsaLink.exe'
$source = 'WsaLink.cs'
$subsystem = 'winexe'
$applicationAttributes = ''
$extensions = @'
        <uap:Extension Category="windows.protocol">
          <uap3:Protocol Name="wsa" Parameters="/open %1"/>
        </uap:Extension>
        <uap:Extension Category="windows.protocol">
          <uap3:Protocol Name="wsa-client" Parameters="/open %1"/>
        </uap:Extension>
'@
if ($Client) {
    $identity = 'GunyahWsa.Client'
    $displayName = 'Gunyah WSA Client'
    $appId = 'WsaClient'
    $executable = 'WsaClient.exe'
    $source = 'WsaClient.cs'
    $subsystem = 'exe'
    $applicationAttributes = ' desktop4:SupportsMultipleInstances="true"'
    $extensions = @'
        <uap5:Extension Category="windows.appExecutionAlias" EntryPoint="Windows.FullTrustApplication">
          <uap5:AppExecutionAlias desktop4:Subsystem="console">
            <uap5:ExecutionAlias Alias="GunyahWsaClient.exe"/>
          </uap5:AppExecutionAlias>
        </uap5:Extension>
'@
}

$stage = Join-Path $env:TEMP ('GunyahLink-' + [guid]::NewGuid().ToString('N'))
New-Item -Path $stage -ItemType Directory | Out-Null
try {
    Add-Type -AssemblyName System.Drawing
    foreach ($size in 44,50,150) {
        $bitmap = [Drawing.Bitmap]::new($size,$size)
        $graphics = [Drawing.Graphics]::FromImage($bitmap)
        $mark = [Drawing.SolidBrush]::new([Drawing.Color]::FromArgb(43,206,168))
        try {
            $graphics.Clear([Drawing.Color]::FromArgb(22,36,46))
            $graphics.FillRectangle($mark, [single]($size * 0.20), [single]($size * 0.30),
                [single]($size * 0.60), [single]($size * 0.12))
            $graphics.FillRectangle($mark, [single]($size * 0.20), [single]($size * 0.58),
                [single]($size * 0.60), [single]($size * 0.12))
            $bitmap.Save((Join-Path $stage "Logo$size.png"),[Drawing.Imaging.ImageFormat]::Png)
        } finally {
            $mark.Dispose()
            $graphics.Dispose()
            $bitmap.Dispose()
        }
    }
    @"
<?xml version="1.0" encoding="utf-8"?>
<Package xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
         xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
         xmlns:uap3="http://schemas.microsoft.com/appx/manifest/uap/windows10/3"
         xmlns:uap5="http://schemas.microsoft.com/appx/manifest/uap/windows10/5"
         xmlns:desktop4="http://schemas.microsoft.com/appx/manifest/desktop/windows10/4"
         xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities"
         IgnorableNamespaces="uap uap3 uap5 desktop4 rescap">
  <Identity Name="$identity" Publisher="$publisher" Version="$Version" ProcessorArchitecture="arm64"/>
  <Properties>
    <DisplayName>$displayName</DisplayName>
    <PublisherDisplayName>Gunyah WSA local test</PublisherDisplayName>
    <Logo>Logo50.png</Logo>
  </Properties>
  <Resources><Resource Language="en-US"/></Resources>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.22000.0" MaxVersionTested="10.0.26200.0"/>
  </Dependencies>
  <Applications>
    <Application Id="$appId" Executable="$executable" EntryPoint="Windows.FullTrustApplication"$applicationAttributes>
      <uap:VisualElements DisplayName="$displayName" Description="Connect WSA operations to the Gunyah VM"
                          Square150x150Logo="Logo150.png" Square44x44Logo="Logo44.png" BackgroundColor="transparent"
                          AppListEntry="none"/>
      <Extensions>
$extensions
      </Extensions>
    </Application>
  </Applications>
  <Capabilities><rescap:Capability Name="runFullTrust"/></Capabilities>
</Package>
"@ | Set-Content -LiteralPath (Join-Path $stage 'AppxManifest.xml') -Encoding UTF8
    if ($Client) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Invoke-WSAClient.ps1'),
            (Join-Path $PSScriptRoot 'Get-WSASettingsPackage.ps1') -Destination $stage
    }
    & $csc /nologo "/target:$subsystem" "/out:$stage\$executable" (Join-Path $PSScriptRoot $source)
    if ($LASTEXITCODE) { throw "Could not compile $executable." }
    & $makeAppx pack /d $stage /p $destination
    if ($LASTEXITCODE) { throw 'The Windows SDK rejected the app link package.' }
    & $signTool sign /fd sha256 /sha1 $signer $destination
    if ($LASTEXITCODE) { throw 'The app link package could not be signed.' }
    & $signTool verify /pa $destination
    if ($LASTEXITCODE) { throw 'The app link package signature could not be verified.' }
} finally {
    if ((Get-Item -LiteralPath $stage).Parent.FullName -eq (Get-Item -LiteralPath $env:TEMP).FullName) {
        $files = 'AppxManifest.xml','Logo44.png','Logo50.png','Logo150.png',$executable,
            'Invoke-WSAClient.ps1','Get-WSASettingsPackage.ps1'
        Remove-Item -LiteralPath ($files | ForEach-Object { Join-Path $stage $_ }) -ErrorAction SilentlyContinue
        if (!(Get-ChildItem -LiteralPath $stage -Force | Select-Object -First 1)) { Remove-Item -LiteralPath $stage }
    }
}
