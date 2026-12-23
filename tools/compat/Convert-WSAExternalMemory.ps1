# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][string]$Report
)
$ErrorActionPreference = 'Stop'
$inputLog = Get-Item -LiteralPath $Log
$extensions = [ordered]@{}
$entries = [ordered]@{}
$readbacks = [ordered]@{}
$layouts = [ordered]@{}
$linearFormats = @()
$selected = $null
$tiling = $null
$feature = $false
foreach ($line in Get-Content -LiteralPath $inputLog.FullName -Encoding UTF8) {
    switch -Regex ($line) {
        '^Selected Adreno: (.+)' { $selected = $Matches[1] }
        '^advertised (\w+)=([01])$' { $extensions[$Matches[1]] = $Matches[2] -eq '1' }
        '^device entry (\w+)=([01])$' { $entries[$Matches[1]] = $Matches[2] -eq '1' }
        '^Host image copy feature=(\d+)' { $feature = $Matches[1] -eq '1' }
        '^Host image copy layouts src=(\d+) dst=(\d+) identical-memory=(\d+)' {
            $layouts.CopySrcCount = [int]$Matches[1]
            $layouts.CopyDstCount = [int]$Matches[2]
            $layouts.IdenticalMemoryTypeRequirements = $Matches[3] -eq '1'
        }
        '^Host copy source layout\[\d+\]=6$' { $layouts.TransferSrcOptimal = $true }
        '^Host copy source layout\[\d+\]=1$' { $layouts.General = $true }
        '^direct-linear format=(\d+) .* color=1 sampled=1 blit=1 usage=0x17 query=0 max=(\d+)x(\d+)' {
            $linearFormats += [int]$Matches[1]
        }
        '^tiling=(optimal|linear) plain ' { $tiling = $Matches[1] }
        '^Host image copy readback (\d+x\d+) layout=(\d+) mode=(\d+) row=(\d+) rc=(-?\d+) RGBA=([\d,]+) badPixels=(\d+) paddingWrites=(\d+) (PASS|FAIL)' {
            if (!$tiling) { throw "No tiling for $line" }
            $key = "$tiling-$($Matches[1])-$($Matches[3])"
            if ($readbacks.Contains($key)) { throw "Duplicate result $key" }
            $readbacks[$key] = [ordered]@{
                Layout = [int]$Matches[2]; RowLength = [int]$Matches[4]; Result = [int]$Matches[5]
                Rgba = $Matches[6]; BadPixels = [long]$Matches[7]; PaddingWrites = [long]$Matches[8]
                Pass = $Matches[9] -eq 'PASS' -and $Matches[5] -eq '0' -and $Matches[7] -eq '0' -and $Matches[8] -eq '0'
            }
        }
    }
}
if (!$selected -or $extensions.Count -lt 8 -or $entries.Count -lt 10) { throw 'Incomplete device report' }
foreach ($mode in 'optimal','linear') {
    $pass = $true
    foreach ($sz in '64x64','800x480','875x617','1295x989','1920x1080') {
        foreach ($pitch in 0,1) {
            $item = $readbacks["$mode-$sz-$pitch"]
            if (!$item -or !$item.Pass) { $pass = $false }
        }
    }
    $layouts["$mode" + 'ReadbackPass'] = $pass
}
$public = @($extensions.Keys | Where-Object {
    $_ -match 'external_memory_(win32|host|fd|dma_buf|android_hardware_buffer)$' -and $extensions[$_]
})
$result = [ordered]@{
    ProbedAt = $inputLog.LastWriteTime.ToString('o'); Selected = $selected
    ExternalExtensions = $extensions; DeviceEntries = $entries
    HostImageCopyFeature = $feature; HostImageCopyLayouts = $layouts
    HostImageCopyReadback = $readbacks; LinearAttachmentFormats = $linearFormats
    PublicExternalMemoryZeroCopy = $(if (!$public.Count) { $false } else { $null })
    HostImageCopyDisplayConstraint = 'Host readback copies bytes. A passing test establishes neither external import nor direct presentation.'
}
[IO.File]::WriteAllText([IO.Path]::GetFullPath($Report), ($result | ConvertTo-Json -Depth 8) + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
[pscustomobject]@{ Cases=$readbacks.Count; Optimal=$layouts.OptimalReadbackPass; Linear=$layouts.LinearReadbackPass; ImportExtensions=$public.Count }
