# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([string]$LlvmBin = 'C:\Program Files\LLVM\bin')
$ErrorActionPreference = 'Stop'
$test = Join-Path $env:TEMP ('WsaRamTest-' + [guid]::NewGuid().ToString('N'))
try {
    & "$LlvmBin\clang.exe" --target=aarch64-pc-windows-msvc -ffreestanding -fno-stack-protector -std=c17 -O2 -Wall -Wextra -Werror -c (Join-Path $PSScriptRoot 'Test-WSARamPlan.c') -o "$test.obj"
    if ($LASTEXITCODE) { throw 'RAM test compilation failed.' }
    & "$LlvmBin\lld-link.exe" /machine:arm64 /entry:RamTest /subsystem:console /nodefaultlib /nologo "/out:$test.exe" "$test.obj"
    if ($LASTEXITCODE) { throw 'RAM test link failed.' }
    & "$test.exe"
    if ($LASTEXITCODE) { throw "RAM test failed at line $LASTEXITCODE." }
    'PASS: 61,440 aligned, page-run, mixed and MDL-only allocation plans, including 2, 6 and 16 GiB, and invalid MDL lengths.'
} finally {
    foreach ($file in "$test.obj","$test.exe") {
        if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
    }
}
