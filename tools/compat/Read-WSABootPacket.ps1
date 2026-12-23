# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory)][string] $Path)

$ErrorActionPreference = 'Stop'
$profile = Get-Item -LiteralPath $Path
if ($profile.Extension -ne '.json' -or $profile.Length -gt 64KB -or
    $profile.BaseName -notmatch '^Android-([1-8])C-([0-9]{4,5})$') {
    throw 'Invalid WSA hardware profile.'
}
$cpuCount = [int]$Matches[1]
$memory = [int]$Matches[2]
$base = Get-Item -LiteralPath (Join-Path $profile.Directory.Parent.FullName 'Android-2C-2048.pgv')
$parts = Get-Content -LiteralPath $profile.FullName -Raw | ConvertFrom-Json
$header = [Convert]::FromBase64String($parts.Header)
$entry = [Convert]::FromBase64String($parts.Entry)
$tail = [Convert]::FromBase64String($parts.Tail)
$entryAt = [int]$parts.EntryOffset
$configAt = [int]$parts.ConfigOffset
$size = [int]$parts.Length
if ($header.Length -ne 112 -or $base.Length -ne $parts.BaseLength -or $base.Length -gt 64MB -or
    $size -lt 112 -or $size -gt 64MB -or $entryAt -lt 112 -or $entryAt + $entry.Length -gt $configAt -or
    $configAt -gt $base.Length -or $configAt + $tail.Length -gt $size -or
    [BitConverter]::ToUInt32($header,8) -ne $size -or [BitConverter]::ToUInt32($header,12) -ne 3) {
    throw 'The WSA boot profile does not match the base packet.'
}
$flags = [BitConverter]::ToUInt32($header,40)
$count = if ($flags -band 0xf0000) { ($flags -shr 16) -band 15 } elseif ($flags -band 1024) { 2 } else { 1 }
$field = [BitConverter]::ToUInt32($header,16)
$mib = if ($flags -band 16384) { $field } elseif ($flags -band 512) { 4096 } else { $field / 1MB }
if ($mib -ne $memory -or $count -ne $cpuCount) { throw 'The requested hardware and packet disagree.' }

# Reconstruct the PGV in memory. The installed base PGV remains read-only.
$packet = [byte[]]::new($size)
$stream = $base.OpenRead()
try {
    $pos = 0
    while ($pos -lt $configAt) {
        $n = $stream.Read($packet, $pos, $configAt - $pos)
        if (!$n) { throw 'Truncated WSA base packet.' }
        $pos += $n
    }
} finally { $stream.Dispose() }
$header.CopyTo($packet, 0)
$entry.CopyTo($packet, $entryAt)
$tail.CopyTo($packet, $configAt)
return ,$packet
