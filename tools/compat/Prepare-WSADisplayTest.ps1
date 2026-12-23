# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stage a self-contained overlay for an existing WSA runtime. Never launch a
# guest, install a service, or overwrite the release package or a previous test.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $ProductionRenderer,
    [string] $OptimalRenderer,
    [string] $AhbLeaseRenderer,
    [string] $HostDriverDirectory,
    [Parameter(Mandatory)][string] $SystemMap,
    [Parameter(Mandatory)][string] $AndroidLibraryDirectory,
    [string] $Root = "$env:USERPROFILE\Desktop\WSA",
    [string] $Destination,
    [string] $Python = 'python.exe',
    [string] $AndroidJar,
    [string] $R8
)
$ErrorActionPreference = 'Stop'
$Root = (Get-Item -LiteralPath $Root).FullName
$runtime = Join-Path $Root 'Runtime-Vulkan'
if (!$Destination) { $Destination = $Root }
$Destination = [IO.Path]::GetFullPath($Destination)
if (!$AndroidJar) { $AndroidJar = Join-Path $Root 'Validation\Direct-Vulkan\Tools\android.jar' }
if (!$R8) { $R8 = Join-Path $Root 'Validation\Direct-Vulkan\Tools\r8.jar' }
$dir = Join-Path $Destination 'Validation\Dma-Swiotlb'
$boot = Join-Path $dir 'Boot'
$native = Join-Path $dir 'Native'
$start = Join-Path $Destination 'Start-WSADmaTest.ps1'
$open = Join-Path $Destination 'Open-WSADmaApp.ps1'
$entry = Join-Path $Destination 'Open-WSADisplayTest.ps1'
$shortcut = Join-Path $Destination 'Open-WSADisplayTest.cmd'
foreach ($path in $boot,$native,$start,$open,$entry,$shortcut) {
    if (Test-Path -LiteralPath $path) { throw "Choose a fresh staging directory. Already present: $path" }
}
if (!$HostDriverDirectory) { $HostDriverDirectory = $runtime }
$hostFiles = 'Build.json','PianoGunyahRmProbeGpu.sys','Read-WSABootPacket.ps1'
$watcher = Join-Path $runtime 'Renderer-Producer\Watch-WSAProducerBoot.ps1'
$inputs = @($ProductionRenderer,$SystemMap,$AndroidJar,$R8,$watcher) +
    @($hostFiles | ForEach-Object { Join-Path $HostDriverDirectory $_ }) +
    @('libandroid.so','libmediandk.so','libc.so' | ForEach-Object { Join-Path $AndroidLibraryDirectory $_ })
if ($OptimalRenderer) { $inputs += $OptimalRenderer }
if ($AhbLeaseRenderer) {
    if (!$OptimalRenderer) { throw 'AHB handoff testing requires the optimal test host.' }
    $inputs += $AhbLeaseRenderer
}
foreach ($file in $inputs) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing input: $file" }
}
& $Python -B (Join-Path $PSScriptRoot 'build_wsa_dma_test.py') $runtime $SystemMap $boot
if ($LASTEXITCODE) { throw 'Could not build the test kernel packet.' }
& $Python -B (Join-Path $PSScriptRoot 'test_wsa_display_dma.py') (Join-Path $boot 'Profiles-Display') --dma 384
if ($LASTEXITCODE) { throw 'The guest memory profiles did not validate.' }
$runner = Join-Path $boot 'Host'
$renderer = Join-Path $boot 'Renderer-Reuse'
New-Item -Path $runner,$renderer -ItemType Directory | Out-Null
foreach ($f in $hostFiles) { Copy-Item -LiteralPath (Join-Path $HostDriverDirectory $f) -Destination $runner }
foreach ($file in 'Run-PianoGunyahRmProbe.ps1','WsaDirectFrame.cs','WsaGfxstream.cs','WsaGfxstreamBridge.cs','WsaDisplayPresenter.cs') {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $file) -Destination $runner
}
Copy-Item -LiteralPath $ProductionRenderer -Destination (Join-Path $renderer 'gfxstream_backend.dll')
Copy-Item -LiteralPath $watcher -Destination $renderer
if ($OptimalRenderer) {
    $opt = Join-Path $boot 'Renderer-Optimal'
    $optHost = Join-Path $boot 'Host-Optimal'
    Copy-Item -LiteralPath $runner -Destination $optHost -Recurse
    New-Item -Path $opt -ItemType Directory | Out-Null
    Copy-Item -LiteralPath $OptimalRenderer -Destination (Join-Path $opt 'gfxstream_backend.dll')
    Copy-Item -LiteralPath $watcher -Destination $opt
    if ($AhbLeaseRenderer) {
        $lease = Join-Path $boot 'Renderer-AhbLease'
        New-Item -Path $lease -ItemType Directory | Out-Null
        Copy-Item -LiteralPath $AhbLeaseRenderer -Destination (Join-Path $lease 'gfxstream_backend.dll')
        Copy-Item -LiteralPath $watcher -Destination $lease
    }
}
& (Join-Path $PSScriptRoot 'Build-WSADirectGuest.ps1') -AndroidJar $AndroidJar -R8 $R8 -AndroidLibraryDirectory $AndroidLibraryDirectory -OutputDirectory $native -NativeReader
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Start-WSA.ps1') -Destination $start
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Open-WSAApp.ps1') -Destination $open
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Open-WSADisplayTest.ps1') -Destination $entry
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'Open-WSADisplayTest.cmd') -Destination $shortcut
Write-Output "Overlay prepared in $Destination. No guest was started."
