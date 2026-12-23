# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $RendererDirectory
)

$ErrorActionPreference = 'Stop'

function Get-PianoSha256([string] $Path) {
    $algorithm = [Security.Cryptography.SHA256]::Create()
    try {
        $stream = [IO.File]::OpenRead($Path)
        try {
            return ([BitConverter]::ToString($algorithm.ComputeHash($stream))).Replace('-', '')
        } finally {
            $stream.Dispose()
        }
    } finally {
        $algorithm.Dispose()
    }
}

$library = Join-Path (Get-Item -LiteralPath $RendererDirectory).FullName 'gfxstream_backend.dll'
$expected = '5FBF290BCCAF0C75E541E3A36C57E25EA0AED4BDBDB2C20D713E8E0FD8951FF1'
if ((Get-PianoSha256 $library) -ne $expected) {
    throw 'This probe requires gfxstream_backend.dll from the original WSA 2407.40000.4.0 ARM64 package.'
}

Add-Type -Path (Join-Path $PSScriptRoot 'WsaGfxstream.cs')


[WsaGraphicsProbe]::Run($library)
