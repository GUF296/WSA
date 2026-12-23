# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory)][string] $OutputDirectory)

$ErrorActionPreference = 'Stop'
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$framework = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319'
$compiler = Join-Path $framework 'csc.exe'
$references = 'PresentationCore.dll','PresentationFramework.dll','WindowsBase.dll' | ForEach-Object {
    '/reference:' + (Join-Path $framework ('WPF\' + $_))
}
$references += '/reference:' + (Join-Path $framework 'System.Xaml.dll')
$target = Join-Path $OutputDirectory 'WsaWindow.exe'
$manifest = Join-Path $PSScriptRoot 'WsaWindow.manifest'
$sources = 'WsaWindow.cs','WsaWindowInput.cs','WsaInputChannel.cs' | ForEach-Object { Join-Path $PSScriptRoot $_ }
& $compiler /nologo /target:winexe /platform:anycpu /optimize+ /codepage:65001 @references "/win32manifest:$manifest" "/out:$target" @sources
if ($LASTEXITCODE -ne 0) { throw 'Unable to compile the WSA window.' }
foreach ($resource in 'WsaWindow.exe.config','WsaWslSpacing.xaml','LICENSE.WslUi.txt') {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $resource) -Destination $OutputDirectory
}

$direct = Join-Path $OutputDirectory 'WsaDirectWindow.exe'
$directSources = 'WsaDirectWindow.cs','WsaDirectFrame.cs' | ForEach-Object { Join-Path $PSScriptRoot $_ }
& $compiler /nologo /target:winexe /platform:anycpu /optimize+ /unsafe+ /codepage:65001 @references "/win32manifest:$manifest" "/out:$direct" @directSources
if ($LASTEXITCODE -ne 0) { throw 'Unable to compile the direct Vulkan app window.' }
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'WsaWindow.exe.config') -Destination "$direct.config"

$bridge = Join-Path $OutputDirectory 'WsaAdbBridge.exe'
$bridgeSource = Join-Path $PSScriptRoot 'WsaAdbBridge.cs'
& $compiler /nologo /target:exe /platform:anycpu /optimize+ "/out:$bridge" $bridgeSource
if ($LASTEXITCODE -ne 0) { throw 'Unable to compile the local WSA ADB bridge.' }

$link = Join-Path $OutputDirectory 'WsaLink.exe'
& $compiler /nologo /target:winexe /platform:anycpu /optimize+ "/out:$link" (Join-Path $PSScriptRoot 'WsaLink.cs')
if ($LASTEXITCODE -ne 0) { throw 'Unable to compile the direct WSA link launcher.' }
