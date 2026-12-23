# SPDX-License-Identifier: BSD-2-Clause-Patent
# Development build only. Pass an isolated checkout with the Windows gfxstream
# changes applied. Source changes require an explicit -ApplyPatch.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [switch]$ApplyPatch,
    [string]$CMake = 'cmake.exe',
    [string]$Ninja = 'ninja.exe',
    [string]$LlvmBin = 'C:\Program Files\LLVM\bin',
    [switch]$ExternalSync,
    [ValidateRange(1,12)][int]$Jobs = 5
)
$ErrorActionPreference = 'Stop'
$src = (Get-Item -LiteralPath $Source).FullName
$build = [IO.Path]::GetFullPath($BuildDirectory)
$out = [IO.Path]::GetFullPath($OutputDirectory)
$patch = Join-Path $PSScriptRoot 'gfxstream-shared-display.patch'
if (!(Test-Path -LiteralPath "$src\host\vulkan\vk_common_operations.cpp")) { throw 'Missing gfxstream checkout.' }
if (Test-Path -LiteralPath "$src\host\include\gfxstream\display-resource-win32.h") {
    & git -C $src apply --check --reverse $patch
    if ($LASTEXITCODE) { throw 'The checkout has differing shared display changes.' }
} else {
    if (!$ApplyPatch) { throw 'Use -ApplyPatch on an isolated Windows gfxstream checkout.' }
    & git -C $src apply --check $patch
    if ($LASTEXITCODE) { throw 'The Windows gfxstream changes must be applied first.' }
    & git -C $src apply $patch
    if ($LASTEXITCODE) { throw 'Failed to apply the shared display changes.' }
}
$backend = Join-Path $build 'gfxstream_backend.dll'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$clang = Join-Path $LlvmBin 'clang-cl.exe'
$link = Join-Path $LlvmBin 'lld-link.exe'
$releaseFlags = '/MT /O2 /DNDEBUG'
if ($ExternalSync) { $releaseFlags += ' /DGFXSTREAM_UNSTABLE_VULKAN_EXTERNAL_SYNC=1' }
$flags = @('-S',$src,'-B',$build,'-G','Ninja',"-DCMAKE_MAKE_PROGRAM=$Ninja",
    "-DCMAKE_C_COMPILER=$clang","-DCMAKE_CXX_COMPILER=$clang","-DCMAKE_LINKER=$link",
    '-DCMAKE_EXE_LINKER_FLAGS=/MANIFEST:NO','-DCMAKE_SHARED_LINKER_FLAGS=/MANIFEST:NO',
    '-DCMAKE_BUILD_TYPE=Release','-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
    '-DCMAKE_TRY_COMPILE_CONFIGURATION=Release',"-DCMAKE_C_FLAGS_RELEASE=$releaseFlags",
    "-DCMAKE_CXX_FLAGS_RELEASE=$releaseFlags",'-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded')
& $CMake @flags
if ($LASTEXITCODE) { throw 'Could not configure the experimental renderer.' }
& $CMake --build $build --target gfxstream_backend --parallel $Jobs
if ($LASTEXITCODE -or !(Test-Path -LiteralPath $backend -PathType Leaf)) { throw 'Renderer build failed.' }
Copy-Item -LiteralPath $backend -Destination $out
Get-Item -LiteralPath (Join-Path $out 'gfxstream_backend.dll')
