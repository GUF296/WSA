# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [string] $AdbPath = (Join-Path $PSScriptRoot 'Platform-Tools\adb.exe'),
    [ValidateRange(1024,65535)][int] $AdbServerPort = 15037,
    [string] $Serial = '127.0.0.1:15555',
    [string] $GuestArtifacts = (Join-Path $PSScriptRoot 'Validation\ZeroCopy\GuestProbe'),
    [string] $RendererLog,
    [string] $OutputPath = (Join-Path $PSScriptRoot 'Validation\ZeroCopy\virtio-capabilities.json')
)

$ErrorActionPreference = 'Stop'
foreach ($file in $AdbPath,
    (Join-Path $GuestArtifacts 'DirectDisplay.jar'),
    (Join-Path $GuestArtifacts 'libwsadirect.so')) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing zero-copy probe file $file."
    }
}

$guestPath = '/data/local/tmp/wsa-zero-copy-probe-' + [guid]::NewGuid().ToString('N')
$adb = @('-P', $AdbServerPort, '-s', $Serial)
try {
    & $AdbPath @adb shell mkdir $guestPath | Out-Null
    if ($LASTEXITCODE) { throw 'Could not create the guest probe directory.' }
    foreach ($file in 'DirectDisplay.jar','libwsadirect.so') {
        & $AdbPath @adb push (Join-Path $GuestArtifacts $file) "$guestPath/$file" | Out-Null
        if ($LASTEXITCODE) { throw "Could not push $file to the Android guest." }
    }
    $command = "chmod 444 $guestPath/DirectDisplay.jar $guestPath/libwsadirect.so && CLASSPATH=$guestPath/DirectDisplay.jar app_process /system/bin WsaDirectDisplay $guestPath/libwsadirect.so params"
    $lines = @(& $AdbPath @adb shell $command)
    if ($LASTEXITCODE) { throw 'The VirtIO GPU capability query failed.' }

    $params = [ordered]@{}
    foreach ($line in $lines) {
        $match = [regex]::Match([string]$line, '^VIRTGPU_PARAM\s+(\d+)\s+(-?\d+)$')
        if ($match.Success) {
            $params[$match.Groups[1].Value] = [int64]$match.Groups[2].Value
        }
    }
    if ($params.Count -ne 8) { throw "The guest returned an incomplete VirtIO GPU capability matrix.`n$($lines -join "`n")" }

    foreach ($id in 1..8) {
        if (!$params.Contains([string]$id) -or $params[[string]$id] -lt 0) {
            throw "GETPARAM $id failed or was missing, capability is unknown."
        }
    }
    $externalMemory = $null
    $externalBlob = $null
    if ($RendererLog -and (Test-Path -LiteralPath $RendererLog -PathType Leaf)) {
        foreach ($line in (Get-Content -LiteralPath $RendererLog -TotalCount 1500)) {
            if ($line -match 'Using Vulkan externalMemoryMode:\s*(\S+)') { $externalMemory = $Matches[1] }
            if ($line -match '\bExternalBlob:\s*(\S+)') { $externalBlob = $Matches[1] }
        }
    }

    $result = [ordered]@{
        ProbedAt = (Get-Date).ToString('o')
        Serial = $Serial
        Device = '/dev/dri/renderD128'
        VirtioGpu = [ordered]@{
            ThreeD = [bool]$params['1']
            CapsetQueryFix = [bool]$params['2']
            ResourceBlob = [bool]$params['3']
            HostVisible = [bool]$params['4']
            CrossDevice = [bool]$params['5']
            ContextInit = [bool]$params['6']
            SupportedCapsetIds = [int64]$params['7']
            ExplicitDebugName = [bool]$params['8']
        }
        Renderer = [ordered]@{
            ExternalMemoryMode = $externalMemory
            ExternalBlob = $externalBlob
        }
        Interpretation = [ordered]@{
            GuestBlobTransport = [bool]$params['3']
            GuestHostVisible = [bool]$params['4']
            CrossDeviceImport = [bool]$params['5']
            # Only a frame-level trace can establish allocation identity.
            EndToEndExternalMemory = $null
        }
    }
    New-Item -ItemType Directory -Path (Split-Path -Parent $OutputPath) -Force | Out-Null
    $result | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $OutputPath -Encoding UTF8
    $result | ConvertTo-Json -Depth 8
} finally {
    & $AdbPath @adb shell "rm -f $guestPath/DirectDisplay.jar $guestPath/libwsadirect.so; rmdir $guestPath" 2>$null | Out-Null
}
