# SPDX-License-Identifier: BSD-2-Clause-Patent
# No host allocation, driver or live guest required.
[CmdletBinding()]
param()
$ErrorActionPreference='Stop'
$file=Join-Path ([IO.Path]::GetTempPath()) ("WsaRamLayout-{0}.json" -f [guid]::NewGuid().ToString('N'))
function New-Trace([string]$Code, [long]$Count, [long]$Bytes, [switch]$Failed) {
    [ordered]@{
        Stage=$(if($Failed){'SCM assign'}else{'Allocate memory'})
        Operation=('0x'+$Code)
        NtStatus=$(if($Failed){'0xC0000186'}else{'0x00000000'})
        RmError=('0x{0:X8}' -f $Count)
        Detail=('0x{0:X16}' -f $Bytes)
    }
}
function Read-Fixture([object[]]$Events, [long]$Ram=6GB, [long]$Count=18427) {
    $g=[ordered]@{MemoryBytes=$Ram; Extents=$Count; Trace=$Events; RunCalls=0; Quarantined=$false; CleanupNtStatus='0x00000000'}
    @{Guest=$g} | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $file -Encoding UTF8
    & (Join-Path $PSScriptRoot 'Get-WSARamLayout.ps1') -Path $file
}
function Confirm-Rejected([object[]]$Events,[string]$Message) {
    try { $null=Read-Fixture $Events }
    catch { if ($_.Exception.Message -like "$Message*") {return}; throw }
    throw "Accepted inconsistent trace, expected $Message"
}
try {
    $regular=@(
        New-Trace '52414D00' 2MB 14MB
        New-Trace '52414D01' 1MB 589MB
        New-Trace '52414D02' 512KB 2069MB
        New-Trace '52414D03' 256KB 2336MB
    )
    $failure=@(
        New-Trace '42000C16' 11730 -2 -Failed
        New-Trace '52414D46' 128 55111974912 -Failed
        New-Trace '52414D47' 128 (4793MB+128KB) -Failed
    )
    $old=Read-Fixture ($regular+@(
        New-Trace '52414D04' 128KB 1136MB
        New-Trace '52414D42' 51 7
        New-Trace '52414D4B' 18427 6GB
    )+$failure)
    if ($old.MemoryMiB -ne 6144 -or $null -ne $old.PageAlignedRuns -or $old.FailedExtent -ne 11730 -or
        $old.ScmRaw -ne '0xFFFFFFFFFFFFFFFE' -or $old.AssignedMiBBeforeFailure -ne 4793.125 -or $old.FailedExtentPages -ne 128) {throw 'Tier5 replay failed.'}
    $mix=$regular+@(
        New-Trace '52414D04' 128KB 1072MB
        New-Trace '52414D52' 128 64MB
        New-Trace '52414D54' 35 371250
        New-Trace '52414D42' 51 135
        New-Trace '52414D50' 6500 18420
        New-Trace '52414D4B' 18427 6GB
    )
    $current=Read-Fixture ($mix+$failure)
    if ($current.PageAlignedRuns -ne 128 -or $current.PageAlignedBytes -ne 64MB -or $current.PageRunSearchMs -ne 37.125 -or
        $current.RunsBelow64KAlignment -ne 35 -or $current.Touched2MiBRegions -ne 6500 -or $current.AllocationCalls -ne 186 -or
        $current.CacheCleanBytes -ne 6GB -or $current.FailedPhysical -ne 55111974912) {throw 'Tier6 mixed replay failed.'}
    $large=Read-Fixture @(
        New-Trace '52414D52' 8192 16GB
        New-Trace '52414D54' 0 350000
        New-Trace '52414D42' 0 8192
        New-Trace '52414D50' 8192 0
        New-Trace '52414D4B' 8192 16GB
    ) 16GB 8192
    if ($large.PageAlignedBytes -ne 16GB -or $large.MemoryMiB -ne 16384) {throw 'Tier6 16 GiB replay failed.'}
    $mix[6].RmError='0x00000081'
    Confirm-Rejected $mix 'Page-run counts disagree'
    $mix[6].RmError='0x00000023'
    $mix[8].RmError='0x00000001'
    Confirm-Rejected $mix 'Physical coverage disagrees'
    $mix[8].RmError='0x00001964'
    $mix[9].Detail='0x0000000080000000'
    Confirm-Rejected $mix 'Cache clean'
    $mix[9].Detail='0x0000000180000000'
    $mix[5].Detail='0x0000000000100000'
    Confirm-Rejected $mix 'Invalid page-aligned'
    $mix[5].Detail='0x0000000004100000'
    Confirm-Rejected $mix 'Guest memory and sum'
    'PASS: legacy SCM failure, mixed page runs, 16 GiB accounting and five inconsistent traces.'
} finally {
    if (Test-Path -LiteralPath $file) {Remove-Item -LiteralPath $file}
}
