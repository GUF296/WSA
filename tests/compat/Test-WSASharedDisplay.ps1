# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build/test tool only. Use a developer shell configured for ARM64 clang-cl,
# the Windows SDK and Vulkan headers. This never opens the VM or its disk.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$GfxstreamSource,
    [Parameter(Mandatory)][string]$Renderer,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$Compiler = 'clang-cl.exe',
    [string]$Icd,
    [switch]$FullSize
)
$ErrorActionPreference = 'Stop'
$source = (Get-Item -LiteralPath $GfxstreamSource).FullName
$backend = (Get-Item -LiteralPath $Renderer).FullName
if (!$Icd) { $Icd = Join-Path (Get-AppxPackage Microsoft.D3DMappingLayers).InstallLocation 'dzn_icd.arm64.json' }
$driver = (Get-Item -LiteralPath $Icd).FullName
$out = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -Path $out -ItemType Directory -Force | Out-Null
$binary = Join-Path $out 'Test-WSAPresent.exe'
& $Compiler /nologo /std:c++17 /EHsc /MT /O2 "/I$source\host\include" "/Fo$out\Test-WSAPresent.obj" "/Fe$binary" (Join-Path $PSScriptRoot 'Test-WSAPresent.cpp') /link /machine:arm64 /manifest:no d3d11.lib dcomp.lib dxgi.lib user32.lib ole32.lib gdi32.lib dwmapi.lib
if ($LASTEXITCODE) { throw 'Shared display probe did not compile.' }
$settings = @{
    VK_DRIVER_FILES=$driver
    WSA_TEST_RENDERER=$backend
    ANDROID_EMU_VK_LOADER_PATH=(Join-Path $env:WINDIR 'System32\vulkan-1.dll')
    GFXSTREAM_GUNYAH_D3D12_DISPLAY='1'
    GFXSTREAM_GUNYAH_STAGED_AHB='0'
    GFXSTREAM_GUNYAH_LINEAR_COLORBUFFER='0'
}
$cases = @('875 616 2 rgba','1294 989 2 rgba','1920 1080 2 rgba','4096 2160 2 rgba','875 616 3 rgba')
if ($FullSize) {
    $cases = @('875 616 2 rgba 875 616','1294 989 2 rgba 1294 989',
               '1920 1080 2 rgba 1920 1080','4096 2160 2 rgba 2048 1080','4096 4096 2 rgba 1664 1664')
}
$previous = @{}
try {
    foreach ($entry in $settings.GetEnumerator()) {
        $previous[$entry.Key] = [Environment]::GetEnvironmentVariable($entry.Key)
        [Environment]::SetEnvironmentVariable($entry.Key,$entry.Value)
    }
    $failed = $false
    $results = foreach ($case in $cases) {
        $argv = $case.Split(' ')
        $name = $case.Replace(' ','-')
        $report = Join-Path $out "$name.txt"
        & $binary @argv 1> $report 2> (Join-Path $out "$name.log")
        $exit = $LASTEXITCODE
        $log = Get-Content -LiteralPath $report -Raw
        $verified = $log -match '\bverified=4/4\b'
        $count = [regex]::Match($log,'unique display ids=(\d+) window=(\d+x\d+) rate=([\d.]+)/s')
        $cross = [regex]::Match($log,'crossAdapterCopies=(\d+)')
        $queue = [regex]::Match($log,'queued=(\d+) skipped=(\d+)')
        $result = if ($exit -eq 0 -and $verified -and $count.Success -and $cross.Success -and
                      $queue.Success -and [int]$count.Groups[1].Value -gt 0 -and $cross.Groups[1].Value -eq '0') {
            'Observed'
        } elseif ($exit -eq 9 -and $verified) {
            'Unconfirmed'
        } else { $failed=$true; 'Failed' }
        [pscustomobject]@{
            Source=($argv[0]+'x'+$argv[1]); Target=$count.Groups[2].Value; Buffers=[int]$argv[2]
            State=$result; Exit=$exit; ColorsVerified=$verified
            Queued=$queue.Groups[1].Value; Skipped=$queue.Groups[2].Value
            UniqueFrames=$count.Groups[1].Value; FramesPerSecond=$count.Groups[3].Value
            CrossAdapterCopies=$cross.Groups[1].Value; Report=$report
        }
    }
    $results | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $out 'Results.json') -Encoding utf8
    $results
    if ($failed) { throw 'One or more shared display cases failed.' }
} finally {
    foreach ($entry in $previous.GetEnumerator()) { [Environment]::SetEnvironmentVariable($entry.Key,$entry.Value) }
}
