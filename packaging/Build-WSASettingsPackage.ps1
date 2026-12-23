# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Output,
    [Parameter(Mandatory)][string] $KitBin,
    [version] $Version = '0.2.10.0',
    [string] $OriginalPackageFile,
    [switch] $IncludeSettingsBroker,
    [string] $CompiledRuntime,
    [ValidatePattern('^[0-9a-fA-F]{40}$')]
    [string] $SigningThumbprint = '21825779F2BBA5E670C1F13D4778A43926D34405',
    [string] $LlvmBin = 'C:\Program Files\LLVM\bin',
    [string] $NativeKit = (Join-Path $env:TEMP 'PianoWdkCheck\c\Include\10.0.26100.0'),
    [string] $NativeMsvc = (Join-Path $env:LOCALAPPDATA 'PianoGpuVerification\native-kit\msvc\VC\Tools\MSVC\14.44.35207')
)
$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path $PSScriptRoot -Parent
$compatRoot = Join-Path $sourceRoot 'tools/compat'
$clientSource = Join-Path $sourceRoot 'src/client/WsaClient.cs'
$clientSources = @(
    $clientSource,
    (Join-Path $sourceRoot 'src/client/WsaLoadingWindow.cs'),
    (Join-Path $sourceRoot 'src/client/GuestBuild.cs'),
    (Join-Path $sourceRoot 'src/shared/WsaAppWindows.cs'),
    (Join-Path $sourceRoot 'src/shared/WsaWindowBrand.cs'),
    (Join-Path $sourceRoot 'src/shared/WsaLaunchHandoff.cs'))
$wpfReferences = 'PresentationCore','PresentationFramework','WindowsBase' | ForEach-Object {
    '/reference:' + (Join-Path $env:WINDIR "Microsoft.NET\FrameworkArm64\v4.0.30319\WPF\$_.dll")
}
$wpfReferences += '/reference:' + (Join-Path $env:WINDIR 'Microsoft.NET\FrameworkArm64\v4.0.30319\System.Xaml.dll')
$winmdReferences = 'Windows.UI','Windows.System','Windows.Foundation','Windows.ApplicationModel' | ForEach-Object {
    '/reference:' + (Join-Path $env:WINDIR "System32\WinMetadata\$_.winmd")
}
$clientCompilerOptions = @('/platform:anycpu','/optimize+','/codepage:65001',
    '/define:WSA_GUI,WSA_RUNTIME,WSA_GUEST_LAUNCH', '/reference:System.Web.Extensions.dll',
    '/reference:System.ServiceProcess.dll', '/reference:System.Runtime.WindowsRuntime.dll',
    '/reference:System.Runtime.dll', '/reference:System.Numerics.dll',
    '/reference:System.Numerics.Vectors.dll') + $wpfReferences + $winmdReferences
$identity = 'GunyahWsa.Settings'
$sdk = Join-Path $KitBin 'arm64'
$compiler = Join-Path $env:WINDIR 'Microsoft.NET\FrameworkArm64\v4.0.30319\csc.exe'
$signer = $SigningThumbprint
$certificate = Get-Item -LiteralPath "Cert:\CurrentUser\My\$signer"
$publisher = [Security.SecurityElement]::Escape($certificate.Subject)
$destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
if (Test-Path -LiteralPath $destination) { throw "Package output already exists: $destination" }

$base = (Get-Item -LiteralPath $env:TEMP).FullName
$work = Join-Path $base ('GunyahSettings-' + [guid]::NewGuid().ToString('N'))
$stage = Join-Path $work 'Package'
$client = Join-Path $stage 'WsaClient'
$resourceSource = Join-Path $work 'Resources'
New-Item -ItemType Directory -Path $client,$resourceSource -Force | Out-Null
try {
    # Reuse the locally installed front end and its resources with the existing Gunyah runtime.
    $files = 'WsaSettings.exe','WsaSettings.winmd','Microsoft.UI.Xaml.winmd',
        'Microsoft.Web.WebView2.Core.dll','Microsoft.Web.WebView2.Core.winmd',
        'appcompatdb.json','appcompatdb_schema.json','Assets','Images','Fonts','Licenses'
    if ($OriginalPackageFile) {
        $archivePath = (Get-Item -LiteralPath $OriginalPackageFile).FullName
        & "$sdk\signtool.exe" verify /pa $archivePath
        if ($LASTEXITCODE) { throw 'Could not verify the original WSA archive signature.' }
        $originalPath = Join-Path $work 'Original'
        New-Item -ItemType Directory -Path $originalPath | Out-Null
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $archive = [IO.Compression.ZipFile]::OpenRead($archivePath)
        try {
            $wanted = $files + @('AppxManifest.xml','resources.pri')
            if ($IncludeSettingsBroker) { $wanted += @('WsaSettingsBroker','WsaProxy') }
            foreach ($entry in $archive.Entries) {
                if (!$entry.Name) { continue }
                $relative = $entry.FullName.Replace('\','/')
                $first = $relative.Split('/')[0]
                if ($first -notin $wanted) { continue }
                $path = [IO.Path]::GetFullPath((Join-Path $originalPath $relative))
                if (!$path.StartsWith($originalPath + '\',[StringComparison]::OrdinalIgnoreCase)) {
                    throw "Invalid path in the original WSA archive: $relative"
                }
                New-Item -ItemType Directory -Path (Split-Path -Parent $path) -Force | Out-Null
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry,$path)
            }
        } finally { $archive.Dispose() }
    } else {
        $original = Get-AppxPackage -Name 'MicrosoftCorporationII.WindowsSubsystemForAndroid'
        if ($original.PackageFamilyName -ne 'MicrosoftCorporationII.WindowsSubsystemForAndroid_8wekyb3d8bbwe' -or
            $original.SignatureKind -ne 'Store' -or $original.Architecture -ne 'Arm64') {
            throw 'Supply the signed ARM64 WSA installer with -OriginalPackageFile, or install the Store package.'
        }
        $originalPath = $original.InstallLocation
    }
    foreach ($file in $files) {
        Copy-Item -LiteralPath (Join-Path $originalPath $file) -Destination $stage -Recurse
    }
    Copy-Item -LiteralPath (Join-Path $originalPath 'resources.pri') -Destination $resourceSource
    if ($CompiledRuntime) {
        # Only stage the compiled front end. Never bundle a development tree,
        # a user profile, a virtual disk, or build tools with the package.
        $commandName = 'WsaCli.exe'
        foreach ($file in 'WsaClient.exe','WsaClient.exe.config','WsaCli.exe','WsaDirectWindow.exe','WsaDirectWindow.exe.config','WsaDisplayPresent.dll',
                'DirectDisplay.jar','libwsadirect.so','VulkanWindow.enabled','Platform-Tools\adb.exe',
                'Platform-Tools\AdbWinApi.dll','Platform-Tools\AdbWinUsbApi.dll','Platform-Tools\NOTICE.txt') {
            $target = Join-Path $client $file
            New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force | Out-Null
            Copy-Item -LiteralPath (Join-Path $CompiledRuntime $file) -Destination $target
        }
    } else {
        $commandName = 'GunyahWsaClient.exe'
        Copy-Item -LiteralPath (Join-Path $compatRoot 'Invoke-WSAClient.ps1'),
            (Join-Path $compatRoot 'Get-WSASettingsPackage.ps1') -Destination $client
    }

    [xml]$originalManifest = Get-Content -LiteralPath (Join-Path $originalPath 'AppxManifest.xml') -Raw
    $clientAlias = ''
    if ($CompiledRuntime) {
        $entry = $originalManifest.SelectSingleNode("//*[local-name()='Application' and @Id='App']/*[local-name()='Extensions']/*[local-name()='Extension' and @Category='windows.appExecutionAlias']")
        if (!$entry -or !$entry.SelectSingleNode(".//*[local-name()='ExecutionAlias' and @Alias='WsaClient.exe']")) {
            throw 'The original WSA client execution alias is missing.'
        }
        $clientAlias = $entry.OuterXml
    }
    $originalIdentity = $originalManifest.Package.Identity
    if ($originalIdentity.Name -ne 'MicrosoftCorporationII.WindowsSubsystemForAndroid' -or
        $originalIdentity.Publisher -ne 'CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US' -or
        $originalIdentity.ProcessorArchitecture -ne 'arm64') {
        throw 'The source is not the original ARM64 WSA package.'
    }
    $frameworks = ($originalManifest.Package.Dependencies.PackageDependency | ForEach-Object OuterXml) -join [Environment]::NewLine
    $webview = ($originalManifest.Package.Extensions.Extension | Where-Object {
        $_.InProcessServer.Path -eq 'Microsoft.Web.WebView2.Core.dll'
    }).OuterXml
    $broker = ''
    $appContainerProxy = ''
    if ($IncludeSettingsBroker) {
        foreach ($directory in 'WsaSettingsBroker','WsaProxy') {
            Copy-Item -LiteralPath (Join-Path $originalPath $directory) -Destination $stage -Recurse
        }
        # The installed AppContainer SID for GunyahWsa.Settings_bgk233ebtk6yp.
        $sid = 'S-1-15-2-336581839-3466158877-2293177301-2976497185-847425688-317332005-1663392731'
        $brokerPath = Join-Path $stage 'WsaSettingsBroker\WsaSettingsBroker.exe'
        $expected = '8A42E3BCCE1D13046156B86EDD7FC9F96B8B6F7077BB011685BA7C39D7521843'
        if ((Get-FileHash -LiteralPath $brokerPath).Hash -ne $expected) {
            throw 'The original WSA 2407.40000.4.0 ARM64 broker is required for the package SID migration.'
        }
        # Retarget only the broker's built-in caller SID to this package's SettingsApp.
        # Preserve the security descriptor's other principals and permissions.
        $oldSid = 'S-1-15-2-4120862662-1149765626-4064695116-299589112-4208539117-2961988684-1460418210'
        $sddlPrefix = 'O:PSG:PSD:(A;;0x3;;;SY)(A;;0x3;;;IU)(A;;0x3;;;PS)(A;;3;;;'
        $from = "$sddlPrefix$oldSid)"
        $to = "$sddlPrefix$sid)"
        $image = [IO.File]::ReadAllBytes($brokerPath)
        $utf16 = [Text.Encoding]::Unicode
        $at = $utf16.GetString($image).IndexOf($from, [StringComparison]::Ordinal)
        if ($at -lt 0 -or $to.Length -gt $from.Length) {
            throw "The broker descriptor could not be migrated (offset $at, source length $($from.Length), replacement length $($to.Length), package SID $sid)."
        }
        $offset = $at * 2
        [Array]::Clear($image, $offset, $from.Length * 2)
        $utf16.GetBytes($to).CopyTo($image, $offset)
        [IO.File]::WriteAllBytes($brokerPath, $image)
        & "$sdk\signtool.exe" sign /fd sha256 /sha1 $signer $brokerPath
        if ($LASTEXITCODE) { throw 'Could not sign the migrated WSA Settings Broker.' }
        # The genuine SettingsApp uses this broker CLSID. Install this version after the Store package is removed.
        $broker = @"
        <com2:Extension Category="windows.comServer">
          <com2:ComServer>
            <com:ExeServer Executable="WsaSettingsBroker\WsaSettingsBroker.exe"
                           LaunchAndActivationPermission="O:SYG:SYD:(A;;11;;;IU)(A;;11;;;$sid)S:(ML;;NX;;;ME)">
              <com:Class Id="92E5D48B-DD18-4339-884F-D6087F81E797" DisplayName="WSA Settings Broker"/>
            </com:ExeServer>
            <com:ExeServer Executable="WsaClient\WsaComHost.exe"
                           LaunchAndActivationPermission="O:SYG:SYD:(A;;11;;;IU)(A;;11;;;$sid)S:(ML;;NX;;;ME)">
              <com:Class Id="E04AE257-E3B5-4A50-830F-7CFB124A8661" DisplayName="WSA Settings Client"/>
            </com:ExeServer>
          </com2:ComServer>
        </com2:Extension>
        <com2:Extension Category="windows.comInterface">
          <com2:ComInterface>
            <com:Interface Id="3C80B0C2-966E-4AC8-BA88-793970E0650B" ProxyStubClsid="76913B52-F9EB-4FAE-8DE7-24C20BDCF37B"/>
            <com:Interface Id="BC35C837-7915-45DE-AC1B-7A743AAD7188" ProxyStubClsid="76913B52-F9EB-4FAE-8DE7-24C20BDCF37B"/>
            <com:ProxyStub Id="76913B52-F9EB-4FAE-8DE7-24C20BDCF37B" Path="WsaProxy\WsaProxy.dll"/>
          </com2:ComInterface>
        </com2:Extension>
"@
        $appContainerProxy = @'
    <Extension Category="windows.activatableClass.proxyStub">
      <ProxyStub ClassId="76913B52-F9EB-4FAE-8DE7-24C20BDCF37B">
        <Path>WsaProxy\WsaProxy.dll</Path>
        <Interface Name="IWsaClient" InterfaceId="BC35C837-7915-45DE-AC1B-7A743AAD7188"/>
        <Interface Name="IWsaSettingsBroker" InterfaceId="3C80B0C2-966E-4AC8-BA88-793970E0650B"/>
      </ProxyStub>
    </Extension>
'@
    }

    @"
<?xml version="1.0" encoding="utf-8"?>
<Package xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
         xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
         xmlns:uap3="http://schemas.microsoft.com/appx/manifest/uap/windows10/3"
         xmlns:uap5="http://schemas.microsoft.com/appx/manifest/uap/windows10/5"
         xmlns:desktop="http://schemas.microsoft.com/appx/manifest/desktop/windows10"
         xmlns:desktop4="http://schemas.microsoft.com/appx/manifest/desktop/windows10/4"
         xmlns:com="http://schemas.microsoft.com/appx/manifest/com/windows10"
         xmlns:com2="http://schemas.microsoft.com/appx/manifest/com/windows10/2"
         xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities"
         IgnorableNamespaces="uap uap3 uap5 desktop desktop4 com com2 rescap">
  <Identity Name="$identity" Publisher="$publisher" Version="$Version" ProcessorArchitecture="arm64"/>
  <Properties>
    <DisplayName>ms-resource:WsaPackageDisplayName</DisplayName>
    <PublisherDisplayName>Windows Subsystem for Android</PublisherDisplayName>
    <Logo>Images\StoreLogo.png</Logo>
  </Properties>
  <Resources>
    <Resource Language="en-US"/>
    <Resource Language="en-GB"/>
    <Resource Language="zh-CN"/>
    <Resource uap:Scale="200"/>
  </Resources>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.22000.120" MaxVersionTested="10.0.26200.0"/>
    $frameworks
  </Dependencies>
  <Applications>
    <Application Id="App" Executable="WsaClient\WsaClient.exe" EntryPoint="Windows.FullTrustApplication">
      <uap:VisualElements DisplayName="ms-resource:WsaDisplayName" Description="ms-resource:WsaDescription"
                          Square150x150Logo="Images\MedTile.png" Square44x44Logo="Images\AppList.png"
                          BackgroundColor="transparent" AppListEntry="none">
        <uap:SplashScreen Image="Images\SplashScreen.png"/>
      </uap:VisualElements>
      <Extensions>
        <uap:Extension Category="windows.protocol">
          <uap3:Protocol Name="wsa" Parameters="/launch %1"/>
        </uap:Extension>
        <uap:Extension Category="windows.protocol">
          <uap3:Protocol Name="wsa-client" Parameters="/deeplink %1"/>
        </uap:Extension>
        $clientAlias
        $broker
      </Extensions>
    </Application>
    <Application Id="Command" Executable="WsaClient\$commandName" EntryPoint="Windows.FullTrustApplication"
                 desktop4:SupportsMultipleInstances="true">
      <uap:VisualElements DisplayName="ms-resource:WsaDisplayName" Description="ms-resource:WsaDescription"
                          Square150x150Logo="Images\MedTile.png" Square44x44Logo="Images\AppList.png"
                          BackgroundColor="transparent" AppListEntry="none"/>
      <Extensions>
        <uap5:Extension Category="windows.appExecutionAlias" EntryPoint="Windows.FullTrustApplication">
          <uap5:AppExecutionAlias desktop4:Subsystem="console">
            <uap5:ExecutionAlias Alias="$commandName"/>
          </uap5:AppExecutionAlias>
        </uap5:Extension>
      </Extensions>
    </Application>
    <Application Id="SettingsApp" Executable="WsaSettings.exe" EntryPoint="WsaSettings.App">
      <uap:VisualElements DisplayName="ms-resource:WsaSettingsDisplayName" Description="ms-resource:WsaSettingsDescription"
                          Square150x150Logo="Images\MedTile.png" Square44x44Logo="Images\AppList.png"
                          BackgroundColor="transparent">
        <uap:SplashScreen Image="Images\SplashScreen.png"/>
      </uap:VisualElements>
      <Extensions>
        <uap:Extension Category="windows.protocol"><uap3:Protocol Name="wsa-settings"/></uap:Extension>
      </Extensions>
    </Application>
  </Applications>
  <Capabilities>
    <Capability Name="internetClient"/>
    <rescap:Capability Name="runFullTrust"/>
  </Capabilities>
  <Extensions>
    $webview
    $appContainerProxy
  </Extensions>
</Package>
"@ | Set-Content -LiteralPath (Join-Path $stage 'AppxManifest.xml') -Encoding UTF8

    $config = Join-Path $work 'PriConfig.xml'
    $zh = Join-Path $resourceSource 'zh-CN'
    New-Item -Path $zh -ItemType Directory | Out-Null
    @'
<?xml version="1.0" encoding="utf-8"?>
<root>
  <data name="WsaDisplayName" xml:space="preserve"><value>适用于 Android™ 的 Windows 子系统</value></data>
  <data name="WsaSettingsDisplayName" xml:space="preserve"><value>适用于 Android™ 的 Windows 子系统</value></data>
  <data name="WsaPackageDisplayName" xml:space="preserve"><value>适用于 Android™ 的 Windows 子系统和 Android 应用</value></data>
</root>
'@ | Set-Content -LiteralPath (Join-Path $zh 'Resources.resw') -Encoding UTF8
    @'
<resources targetOsVersion="10.0.0" majorVersion="1">
  <index root="\" startIndexAt="">
    <default><qualifier name="Language" value="en-US"/></default>
    <indexer-config type="folder" foldernameAsQualifier="true" filenameAsQualifier="true" qualifierDelimiter="."/>
    <indexer-config type="resw" convertDotsToSlashes="true"/>
    <indexer-config type="PRI"/>
  </index>
</resources>
'@ | Set-Content -LiteralPath $config -Encoding UTF8
    & "$sdk\makepri.exe" new /pr $resourceSource /cf $config /in $identity /of (Join-Path $stage 'resources.pri')
    if ($LASTEXITCODE) { throw 'Could not index the original SettingsApp resources for the test package.' }
    if (!$CompiledRuntime) {
        & $compiler /nologo @clientCompilerOptions /target:winexe "/out:$client\WsaClient.exe" @clientSources
        if ($LASTEXITCODE) { throw 'Could not compile the WSA client.' }
        & $compiler /nologo @clientCompilerOptions /target:exe "/out:$client\$commandName" @clientSources
        if ($LASTEXITCODE) { throw 'Could not compile the WSA command line client.' }
    }
    if ($IncludeSettingsBroker) {
        $nativeBuild = @{ Output=(Join-Path $client 'WsaComHost.exe'); Scratch=$work
                          LlvmBin=$LlvmBin; NativeKit=$NativeKit; NativeMsvc=$NativeMsvc }
        & (Join-Path $compatRoot 'Build-WSAComHost.ps1') @nativeBuild
    }
    & "$sdk\makeappx.exe" pack /d $stage /p $destination
    if ($LASTEXITCODE) { throw 'The Windows SDK rejected the Settings test package.' }
    & "$sdk\signtool.exe" sign /fd sha256 /sha1 $signer $destination
    if ($LASTEXITCODE) { throw 'Could not sign the Settings test package.' }
    & "$sdk\signtool.exe" verify /pa $destination
    if ($LASTEXITCODE) { throw 'Could not verify the Settings test package signature.' }
} finally {
    $temporary = Get-Item -LiteralPath $work
    if ($temporary.Parent.FullName -eq $base -and $temporary.Name -match '^GunyahSettings-[a-f0-9]{32}$') {
        Remove-Item -LiteralPath $temporary.FullName -Recurse -Force
    }
}
