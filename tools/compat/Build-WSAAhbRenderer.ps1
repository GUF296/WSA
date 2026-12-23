# SPDX-License-Identifier: BSD-2-Clause-Patent
# Developer build only. Never installs a renderer, changes boot profiles, or starts a guest.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$WorkDirectory,
    [ValidateSet('Upstream','Windows','Optimal')][string]$SourceStage = 'Upstream',
    [switch]$Probe,
    [switch]$PrepareOnly,
    [string]$CMake = 'cmake.exe',
    [string]$Ninja = 'ninja.exe',
    [string]$LlvmBin = 'C:\Program Files\LLVM\bin',
    [ValidateRange(1,12)][int]$Jobs = 5
)
$ErrorActionPreference = 'Stop'
$sourcePath = (Get-Item -LiteralPath $Source).FullName.TrimEnd('\')
$work = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($WorkDirectory).TrimEnd('\')
if (!(Test-Path -LiteralPath "$sourcePath\host\vulkan\vk_decoder_global_state.cpp" -PathType Leaf)) {
    throw 'Provide a gfxstream source tree for revision d13e5bf96b75fd98e2c42a4c269cc86cde543bfb.'
}
if ((Test-Path -LiteralPath $work) -or ($work+'\').StartsWith(($sourcePath+'\'),[StringComparison]::OrdinalIgnoreCase)) {
    throw 'Use a fresh work directory outside the source tree.'
}
$tree = Join-Path $work 'source'
$build = Join-Path $work 'build'
$kind = if ($Probe) { 'Probe' } else { 'Guest' }
$dest = Join-Path $work $kind
[void](New-Item -ItemType Directory -Path $tree -Force)
[void](New-Item -ItemType Directory -Path $dest)
# Never patch the caller's checkout. Exclude only repository metadata.
Get-ChildItem -LiteralPath $sourcePath -Force | Where-Object Name -ne '.git' |
    ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $tree -Recurse -Force }
$patches = @()
if ($SourceStage -eq 'Upstream') { $patches += 'gfxstream-gunyah-windows.patch' }
if ($SourceStage -ne 'Optimal') { $patches += 'gfxstream-optimal-window.patch' }
$patches += @('gfxstream-ahb-lease.patch','gfxstream-ahb-timing.patch',
    'gfxstream-sf-sampled.patch','gfxstream-sf-idle.patch')
if ($Probe) {
    $patches += @('gfxstream-producer-probe.patch','gfxstream-optimal-probe.patch',
        'gfxstream-ahb-lease-probe.patch','gfxstream-sf-sampled-probe.patch')
}
# git apply may silently skip paths inside a parent worktree. Use a private
# repository so every hunk is checked against the copied source at its root.
& git -C $tree init -q
if ($LASTEXITCODE) { throw 'Cannot initialize the isolated patch directory.' }
foreach ($name in $patches) {
    $patch = Join-Path $PSScriptRoot $name
    & git -C $tree -c core.autocrlf=false apply --check $patch
    if ($LASTEXITCODE) { throw "Unexpected source for $name at stage $SourceStage." }
    & git -C $tree -c core.autocrlf=false apply $patch
    if ($LASTEXITCODE) { throw "Failed to apply $name." }
}
$vk = Join-Path $tree 'host\vulkan'
foreach ($name in @('WsaStagingMerge.h','WsaFenceWait.h')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $name) -Destination $vk
}
$withProbe = Select-String -LiteralPath "$vk\vk_common_operations.cpp" -SimpleMatch 'WSA probe complete size=' -Quiet
if ([bool]$Probe -ne [bool]$withProbe -or
    (!(Select-String -LiteralPath "$vk\vk_decoder_global_state.cpp" -SimpleMatch 'WSA SF cached' -Quiet))) {
    throw 'The resulting renderer variant is incorrect.'
}
$manifest = [ordered]@{Variant=$kind; SourceStage=$SourceStage; Patches=$patches; Built=$false}
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$dest\build.json" -Encoding UTF8
if ($PrepareOnly) { Get-Item -LiteralPath $tree; return }
$bin = $LlvmBin.Replace('\','/')
$make = (Get-Command $Ninja -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
$flags = @('-S',$tree,'-B',$build,'-G','Ninja',"-DCMAKE_MAKE_PROGRAM:FILEPATH=$make",
    "-DCMAKE_C_COMPILER=$bin/clang-cl.exe","-DCMAKE_CXX_COMPILER=$bin/clang-cl.exe",
    "-DCMAKE_LINKER=$bin/lld-link.exe","-DCMAKE_RC_COMPILER:FILEPATH=$bin/llvm-rc.exe",
    '-DCMAKE_EXE_LINKER_FLAGS=/MANIFEST:NO','-DCMAKE_SHARED_LINKER_FLAGS=/MANIFEST:NO',
    '-DCMAKE_BUILD_TYPE=Release','-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
    '-DCMAKE_TRY_COMPILE_CONFIGURATION=Release','-DCMAKE_C_FLAGS_RELEASE=/MT /O2 /DNDEBUG',
    '-DCMAKE_CXX_FLAGS_RELEASE=/MT /O2 /DNDEBUG','-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded')
& $CMake @flags
if ($LASTEXITCODE) { throw 'The ARM64 renderer configuration failed.' }
& $CMake --build $build --target gfxstream_backend --parallel $Jobs
if ($LASTEXITCODE) { throw 'The renderer build failed.' }
Copy-Item -LiteralPath "$build\gfxstream_backend.dll" -Destination $dest
$manifest.Built = $true
$manifest.Sha256 = (Get-FileHash -LiteralPath "$dest\gfxstream_backend.dll" -Algorithm SHA256).Hash
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$dest\build.json" -Encoding UTF8
Get-Item -LiteralPath "$dest\gfxstream_backend.dll"
