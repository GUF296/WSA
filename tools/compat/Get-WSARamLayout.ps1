# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory,ValueFromPipeline,ValueFromPipelineByPropertyName)]
    [Alias('FullName')][string]$Path
)
process {
    $report=Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
    $guest=$report.Guest
    $tiers=[ordered]@{}
    $total=0L
    $pageRuns=$pageRunBytes=$pageRunMs=$unaligned64K=$touched=$shortExtents=$scmRaw=$null
    $failure=$null
    $assigned=$null
    $failedPages=$null
    $failedPhysical=$null
    $regions=$batches=$windows=$cleaned=$contiguousCalls=$null
    $contiguousPreferredMiB=$contiguousBytes=$allocationCalls=$null
    foreach ($event in $guest.Trace) {
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -match '^0x52414D0([0-5])$') {
            $alignment=[Convert]::ToInt32($event.RmError,16)
            $bytes=[Convert]::ToInt64($event.Detail,16)
            if ($alignment -ne (2MB -shr [int]$Matches[1]) -or $bytes -le 0 -or $bytes % $alignment) {
                throw "Invalid allocation record in $Path"
            }
            $tiers.Add(('{0} KiB' -f ($alignment/1KB)), ($bytes/1MB))
            $total+=$bytes
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D52') {
            $pageRuns=[Convert]::ToUInt32($event.RmError,16)
            $pageRunBytes=[Convert]::ToInt64($event.Detail,16)
            if ($pageRunBytes % 64KB -or $pageRunBytes -lt $pageRuns * 384KB -or $pageRunBytes -gt $pageRuns * 2MB) {
                throw "Invalid page-aligned run record in $Path"
            }
            $total+=$pageRunBytes
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D54') {
            $unaligned64K=[Convert]::ToUInt32($event.RmError,16)
            $pageRunMs=[Convert]::ToInt64($event.Detail,16)/10000
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D50') {
            $touched=[Convert]::ToUInt32($event.RmError,16)
            $shortExtents=[Convert]::ToInt64($event.Detail,16)
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D42') {
            $batches=[Convert]::ToUInt32($event.RmError,16)
            $contiguousCalls=[Convert]::ToInt64($event.Detail,16)
            $allocationCalls=$batches+$contiguousCalls
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D4B') {
            $regions=[Convert]::ToUInt32($event.RmError,16)
            $cleaned=[Convert]::ToInt64($event.Detail,16)
            if ($event.NtStatus -eq '0x00000000' -and ($cleaned -ne $guest.MemoryBytes -or $regions -ne $guest.Extents)) {
                throw "Cache clean or physical run count does not match the guest in $Path"
            }
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D57') {
            $regions=$guest.Extents
            $allocationCalls=[Convert]::ToInt64($event.Detail,16)
            $windows=$allocationCalls
        }
        if ($event.Stage -eq 'Allocate memory' -and $event.Operation -eq '0x52414D43') {
            $contiguousPreferredMiB=[Convert]::ToInt64($event.RmError,16)/1MB
            $contiguousBytes=[Convert]::ToInt64($event.Detail,16)
        }
        if ($event.Stage -eq 'SCM assign' -and $event.NtStatus -ne '0x00000000') {
            if ($event.Operation -eq '0x42000C16' -and $event.RmError -ne '0x50424C4B') {
                $failure=[Convert]::ToUInt32($event.RmError,16)
                $scmRaw=$event.Detail
            } elseif ($event.Operation -eq '0x52414D46') {
                $failedPages=[Convert]::ToInt32($event.RmError,16)
                $failedPhysical=[Convert]::ToUInt64($event.Detail,16)
            } elseif ($event.Operation -eq '0x52414D47') {
                $assigned=[Convert]::ToInt64($event.Detail,16)/1MB
                $failedPages=[Convert]::ToInt32($event.RmError,16)
            }
        }
    }
    if ($null -ne $pageRuns -and ($unaligned64K -gt $pageRuns -or
        ($null -ne $contiguousCalls -and $pageRuns -gt $contiguousCalls))) {
        throw "Page-run counts disagree in $Path"
    }
    if ($null -ne $touched -and $guest.MemoryBytes -and
        ($shortExtents -gt $guest.Extents -or $touched -lt [math]::Ceiling($guest.MemoryBytes / 2MB))) {
        throw "Physical coverage disagrees with guest size in $Path"
    }
    if ($total -and $guest.MemoryBytes -and $guest.MemoryBytes -ne $total) {
        throw "Guest memory and sum of allocated tiers disagree in $Path"
    }
    [pscustomobject]@{
        Run=Split-Path (Split-Path ([IO.Path]::GetFullPath($Path)) -Parent) -Leaf
        Driver=$report.DriverSha256
        Finished=$report.FinishedAt
        Stage=$guest.Stage
        Status=$guest.NtStatus
        MemoryMiB=$(if ($guest.MemoryBytes) { $guest.MemoryBytes / 1MB })
        Extents=$guest.Extents
        MiBByAlignment=[pscustomobject]$tiers
        PhysicalRuns=$regions
        CacheCleanBytes=$cleaned
        ContiguousCalls=$contiguousCalls
        AllocationBatches=$batches
        AllocationWindows=$windows
        ContiguousPreferredMiB=$contiguousPreferredMiB
        ContiguousBytes=$contiguousBytes
        AllocationCalls=$allocationCalls
        PageAlignedRuns=$pageRuns
        PageAlignedBytes=$pageRunBytes
        PageRunSearchMs=$pageRunMs
        RunsBelow64KAlignment=$unaligned64K
        Touched2MiBRegions=$touched
        ExtentsBelow2MiB=$shortExtents
        ScmRaw=$scmRaw
        FailedExtent=$failure
        AssignedMiBBeforeFailure=$assigned
        FailedPhysical=$failedPhysical
        FailedExtentPages=$failedPages
        VcpuCalls=$guest.RunCalls
        CleanupStatus=$guest.CleanupNtStatus
        Quarantined=$guest.Quarantined
        Error=$report.Error
    }
}
