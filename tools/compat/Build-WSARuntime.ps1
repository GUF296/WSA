# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [Parameter(Mandatory)][string]$GuestArtifacts,
    [string]$HostOutputDirectory,
    [string]$BrandAssets,
    [switch]$OptimalWindowTest,
    [string]$DisplayHelper,
    [Parameter(Mandatory)][string]$PlatformTools
)
$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$clientRoot = Join-Path $sourceRoot 'src/client'
$sharedRoot = Join-Path $sourceRoot 'src/shared'
$windowRoot = Join-Path $sourceRoot 'src/window'
$hostRoot = Join-Path $sourceRoot 'src/host'
$adbRoot = Join-Path $sourceRoot 'src/adb'
$framework = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319'
$csc = Join-Path $framework 'csc.exe'
$wpf = 'PresentationCore','PresentationFramework','WindowsBase' | ForEach-Object {
    '/reference:' + (Join-Path $framework "WPF\$_.dll")
}
$wpf += '/reference:' + (Join-Path $framework 'System.Xaml.dll')
$metadata = Join-Path $env:WINDIR 'System32\WinMetadata'
$composition = @('/reference:System.Runtime.WindowsRuntime.dll','/reference:System.Runtime.dll',
    '/reference:System.Numerics.dll','/reference:System.Numerics.Vectors.dll')
foreach ($api in 'Windows.UI','Windows.System','Windows.Foundation','Windows.ApplicationModel') {
    $composition += '/reference:' + (Join-Path $metadata "$api.winmd")
}
$out = [IO.Path]::GetFullPath($OutputDirectory)
$guest = (Get-Item -LiteralPath $GuestArtifacts).FullName
$tools = (Get-Item -LiteralPath $PlatformTools).FullName
New-Item -ItemType Directory -Force -Path "$out\Platform-Tools" | Out-Null
$common = @('/nologo','/platform:anycpu','/optimize+','/codepage:65001',
            ('/win32manifest:' + (Join-Path $sharedRoot 'WsaWindow.manifest')))
if ($BrandAssets) {
    $common += '/win32icon:' + (Get-Item -LiteralPath (Join-Path $BrandAssets 'app.ico')).FullName
    New-Item -ItemType Directory -Force -Path "$out\Assets" | Out-Null
    Copy-Item -LiteralPath "$BrandAssets\app.ico","$BrandAssets\LatteLogo.png" -Destination "$out\Assets"
}
$version = Join-Path ([IO.Path]::GetTempPath()) ("WSA-{0}.cs" -f [guid]::NewGuid().ToString('N'))
try {
    $id = foreach ($file in 'DirectDisplay.jar','libwsadirect.so') {
        Copy-Item -LiteralPath (Join-Path $guest $file) -Destination $out
        (Get-FileHash -LiteralPath (Join-Path $out $file)).Hash.Substring(0,16).ToLowerInvariant()
    }
    ('internal static class GuestBuild { public const string Id = "' + ($id -join '') + '"; }') |
        Set-Content -LiteralPath $version -Encoding ASCII
    foreach ($file in 'adb.exe','AdbWinApi.dll','AdbWinUsbApi.dll','NOTICE.txt') {
        Copy-Item -LiteralPath (Join-Path $tools $file) -Destination "$out\Platform-Tools"
    }
    $windowSources = @((Join-Path $windowRoot 'WsaDirectWindow.cs'),(Join-Path $sharedRoot 'WsaDirectFrame.cs'))
    # Older helpers accept four arguments only. Keep the cached transport
    # but use the host's existing activity launch for those JARs.
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive=[IO.Compression.ZipFile]::OpenRead((Join-Path $out 'DirectDisplay.jar'))
    try {
        $activityLaunch=$null -ne $archive.GetEntry('META-INF/wsa/launch-activity-v1')
    } finally { $archive.Dispose() }
    if ($activityLaunch) { $common += '/define:WSA_GUEST_LAUNCH' }
    $common += '/define:WSA_RUNTIME'
    $appWindows = Join-Path $sharedRoot 'WsaAppWindows.cs'
    $branding = @((Join-Path $sharedRoot 'WsaWindowBrand.cs'),(Join-Path $sharedRoot 'WsaLaunchHandoff.cs'))
    foreach ($target in 'WsaClient','WsaCli') {
        $kind = if ($target -eq 'WsaClient') { 'winexe' } else { 'exe' }
        $extra = @()
        if ($kind -eq 'winexe') {
            $extra = @('/define:WSA_GUI','/main:WsaClient') + $branding + $wpf + $composition +
                (Join-Path $clientRoot 'WsaLoadingWindow.cs')
            if ($OptimalWindowTest) {
                $extra += @('/define:WSA_OPTIMAL_TEST',(Join-Path $PSScriptRoot 'WsaOptimalTest.cs'))
            }
            Copy-Item -LiteralPath (Join-Path $sharedRoot 'WsaWindow.exe.config') -Destination "$out\WsaClient.exe.config"
        }
        & $csc @common "/target:$kind" /reference:System.Web.Extensions.dll /reference:System.ServiceProcess.dll "/out:$out\$target.exe" @extra (Join-Path $clientRoot 'WsaClient.cs') $version $appWindows
        if ($LASTEXITCODE) { throw "Failed to build $target." }
    }
    & $csc @common /target:winexe /unsafe+ @wpf "/out:$out\WsaDirectWindow.exe" @windowSources $appWindows @branding
    if ($LASTEXITCODE) { throw 'Failed to build app window.' }
    Copy-Item -LiteralPath (Join-Path $sharedRoot 'WsaWindow.exe.config') -Destination "$out\WsaDirectWindow.exe.config"
    [IO.File]::WriteAllText("$out\VulkanWindow.enabled",'')
    if ($DisplayHelper) {
        Copy-Item -LiteralPath (Get-Item -LiteralPath $DisplayHelper).FullName -Destination "$out\WsaDisplayPresent.dll"
    }
    & $csc /nologo /target:exe /platform:anycpu /optimize+ "/out:$out\WsaAdbBridge.exe" (Join-Path $adbRoot 'WsaAdbBridge.cs')
    if ($LASTEXITCODE) { throw 'Failed to build ADB bridge.' }
    if ($HostOutputDirectory) {
        $hostOut = [IO.Path]::GetFullPath($HostOutputDirectory)
        New-Item -ItemType Directory -Path $hostOut -Force | Out-Null
        $hostSources = (Join-Path $hostRoot 'WsaBootProfile.cs'),(Join-Path $hostRoot 'WsaGfxstream.cs'),
            (Join-Path $hostRoot 'WsaGfxstreamBridge.cs'),(Join-Path $sharedRoot 'WsaDirectFrame.cs'),
            (Join-Path $PSScriptRoot 'WsaDisplayPresenter.cs')
        & $csc /nologo /target:library /platform:anycpu /unsafe+ /optimize+ /codepage:65001 /reference:System.Runtime.Serialization.dll "/out:$hostOut\WsaHost.Core.dll" @hostSources
        if ($LASTEXITCODE) { throw 'Failed to build host core.' }
        Copy-Item -LiteralPath "$out\WsaAdbBridge.exe" -Destination $hostOut
    }
    if (Get-ChildItem -LiteralPath $out -Recurse -File | Where-Object Extension -in '.cmd','.bat','.ps1','.vbs','.js') {
        throw 'The runtime directory contains scripts. Build into a clean output directory.'
    }
} finally {
    if (Test-Path -LiteralPath $version) { Remove-Item -LiteralPath $version }
}
