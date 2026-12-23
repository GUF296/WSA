# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Output,
    [Parameter(Mandatory)][string] $Scratch,
    [Parameter(Mandatory)][string] $LlvmBin,
    [Parameter(Mandatory)][string] $NativeKit,
    [Parameter(Mandatory)][string] $NativeMsvc
)

$ErrorActionPreference = 'Stop'
$imports = @{
    kernel32 = 'GetEnvironmentVariableW','lstrcatW','lstrlenA','CreateFileW','WriteFile','CloseHandle',
        'SetEvent','GetProcessHeap','HeapAlloc','HeapFree','CreateEventW','WaitForSingleObject',
        'LocalFree','GetLastError','ExitProcess','AcquireSRWLockExclusive','ReleaseSRWLockExclusive',
        'GetModuleFileNameW','CreateProcessW','GetExitCodeProcess'
    advapi32 = 'ConvertStringSecurityDescriptorToSecurityDescriptorW','InitializeSecurityDescriptor',
        'GetSecurityDescriptorOwner','GetSecurityDescriptorGroup','GetSecurityDescriptorDacl',
        'SetSecurityDescriptorOwner','SetSecurityDescriptorGroup','SetSecurityDescriptorDacl'
    ole32 = 'CoAddRefServerProcess','CoReleaseServerProcess','CoInitializeSecurity','CoRegisterClassObject',
        'CoRevokeClassObject','CoInitializeEx','CoUninitialize'
    oleaut32 = 'SysStringLen'
    ucrtbase = 'memset'
}
$libraries = foreach ($dll in $imports.Keys) {
    $definition = Join-Path $Scratch "$dll.def"
    $lib = Join-Path $Scratch "$dll.lib"
    @("LIBRARY $dll.dll",'EXPORTS') + $imports[$dll] | Set-Content -LiteralPath $definition -Encoding Ascii
    & "$LlvmBin\llvm-dlltool.exe" -m arm64 -d $definition -l $lib
    if ($LASTEXITCODE) { throw "Could not generate the ARM64 import library for $dll." }
    $lib
}
$cl = Join-Path $NativeMsvc 'bin\Hostarm64\arm64\cl.exe'
$link = Join-Path $NativeMsvc 'bin\Hostarm64\arm64\link.exe'
$includes = @("/I$NativeMsvc\include","/I$NativeKit\um","/I$NativeKit\shared","/I$NativeKit\ucrt")
$sourceRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$source = Join-Path $sourceRoot 'src/native/WsaComHost.cpp'
$object = Join-Path $Scratch 'WsaComHost.obj'
& $cl /nologo /c /O2 /GS- /GR- /Zl /W4 /std:c++17 @includes $source "/Fo$object"
if ($LASTEXITCODE) { throw 'Could not compile the native WSA COM host.' }
$linkOptions = '/nologo','/nodefaultlib','/subsystem:windows','/machine:arm64','/entry:WsaComMain',
    '/dynamicbase','/nxcompat','/incremental:no',"/out:$Output"
& $link @linkOptions $object @libraries
if ($LASTEXITCODE) { throw 'Could not link the native WSA COM host.' }
