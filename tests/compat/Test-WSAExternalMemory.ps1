# SPDX-License-Identifier: BSD-2-Clause-Patent
# Native ARM64 probes. No guest, driver, physical disk or system configuration is involved.
[CmdletBinding()]
param(
    [string]$Root = "$env:USERPROFILE\Desktop\WSA",
    [string]$EnvironmentScript,
    [string]$OutputDirectory = (Join-Path $env:TEMP ('WSA-Vulkan-' + [guid]::NewGuid().ToString('N'))),
    [string]$LibraryDirectory,
    [switch]$Attachments,
    [ValidateRange(0,4000)][int]$FencePollUs = 0
)
$ErrorActionPreference = 'Stop'
if (!$EnvironmentScript) { $EnvironmentScript = Join-Path $Root 'Validation\ZeroCopy-Producer\env.ps1' }
if (!$LibraryDirectory) { $LibraryDirectory = Join-Path $Root 'Validation\ZeroCopy\ExternalMemoryProbe\libs' }
$dest = [IO.Path]::GetFullPath($OutputDirectory)
[void][IO.Directory]::CreateDirectory($dest)
$saved = @{}
foreach ($key in 'PATH','LIB','INCLUDE','LINK','WSA_BENCH_POLL_US') {
    $saved[$key] = [Environment]::GetEnvironmentVariable($key)
}
try {
    if ($EnvironmentScript -and (Test-Path -LiteralPath $EnvironmentScript)) { . $EnvironmentScript }
    $env:LIB = "$LibraryDirectory;$env:LIB"
    $env:WSA_BENCH_POLL_US = [string]$FencePollUs
    $cc = (Get-Command clang-cl.exe -ErrorAction Stop).Source
    $name = if ($Attachments) { 'Test-WSALinearAttachment' } else { 'Test-WSAExternalMemory' }
    $flags = @('/nologo','/O2','/W3','/std:c17','/MT','/TC')
    if ($Attachments) { $flags += '/DWSA_LINEAR_BENCH' }
    $flags += @((Join-Path $PSScriptRoot 'Test-WSAExternalMemory.c'),"/Fo$dest\$name.obj","/Fe$dest\$name.exe",
        '-fuse-ld=lld','/link','/machine:arm64','/subsystem:console','/nodefaultlib:oldnames.lib',
        '/nodefaultlib:runtimeobject.lib','/nodefaultlib:libucrt.lib','/nodefaultlib:uuid.lib',
        'kernel32.lib','ucrt.lib','libvcruntime.lib','libcmt.lib')
    & $cc @flags
    if ($LASTEXITCODE) { throw "ARM64 probe compilation failed ($LASTEXITCODE)" }
    $log = Join-Path $dest "$name.txt"
    $p = Start-Process -FilePath "$dest\$name.exe" -WindowStyle Hidden -RedirectStandardError $log -PassThru -Wait
    if ($p.ExitCode) { throw "Probe exited with $($p.ExitCode). See $log" }
    if (!$Attachments) {
        & (Join-Path $PSScriptRoot 'Convert-WSAExternalMemory.ps1') -Log $log -Report "$dest\$name.json"
    } else {
        $rows = foreach ($line in Get-Content -LiteralPath $log) {
            if ($line -match '^bench round=(\d+) path=(\w+) input=(\d+x\d+) output=(\d+x\d+) pitch=(\d+) samples=(\d+) p50=([\d.]+) p95=([\d.]+) gpu50=([\d.]+) gpu95=([\d.]+) polled=(\d+) srcBad=0 dstBad=0 PASS$') {
                [pscustomobject]@{
                    Round=[int]$Matches[1]; Path=$Matches[2]; InputSize=$Matches[3]; OutputSize=$Matches[4]
                    Pitch=[int]$Matches[5]; Samples=[int]$Matches[6]; P50Ms=[double]$Matches[7]
                    P95Ms=[double]$Matches[8]; Gpu50Ms=[double]$Matches[9]; Gpu95Ms=[double]$Matches[10]
                    PollUs=$FencePollUs; Polled=[int]$Matches[11]
                }
            }
        }
        if ($rows.Count -ne 36 -or @($rows | Group-Object Round,Path,InputSize).Count -ne 36) {
            throw "Incomplete attachment matrix. See $log"
        }
        $csvOptions = @{ Encoding='UTF8' }
        if ($PSVersionTable.PSVersion.Major -lt 6) { $csvOptions.NoTypeInformation=$true }
        $rows | Export-Csv "$dest\$name.csv" @csvOptions
        "PASS: $($rows.Count) attachment/resize checks. Readback excluded from timing."
    }
    "Results in $dest"
} finally {
    foreach ($key in $saved.Keys) { [Environment]::SetEnvironmentVariable($key,$saved[$key]) }
}
