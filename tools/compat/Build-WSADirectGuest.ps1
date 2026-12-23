# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $AndroidJar,
    [Parameter(Mandatory)][string] $R8,
    [Parameter(Mandatory)][string] $AndroidLibraryDirectory,
    [Parameter(Mandatory)][string] $OutputDirectory,
    [switch] $NativeReader,
    [string] $LlvmBin = 'C:\Program Files\LLVM\bin'
)

$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$androidRoot = Join-Path $sourceRoot 'guest/android'
$AndroidJar = (Get-Item -LiteralPath $AndroidJar).FullName
$R8 = (Get-Item -LiteralPath $R8).FullName
$AndroidLibraryDirectory = (Get-Item -LiteralPath $AndroidLibraryDirectory).FullName
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$javac = (Get-Command javac.exe).Source
$jdk = Split-Path -Parent (Split-Path -Parent $javac)
$java = Join-Path $jdk 'bin\java.exe'
$tempDir = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$work = Join-Path $tempDir ('WsaDirectGuest-' + [guid]::NewGuid().ToString('N'))
$include = Join-Path $work 'Include'
$classes = Join-Path $work 'Classes'
New-Item -ItemType Directory -Path $include,$classes -Force | Out-Null
try {
    # Use the JDK's common JNI table with the Linux ARM64 JNI types.
    # The freestanding helper does not call any stdio functions.
    New-Item -ItemType File -Path (Join-Path $include 'stdio.h') | Out-Null
    @('#define JNIEXPORT __attribute__((visibility("default")))',
      '#define JNIIMPORT','typedef int jint;','typedef long long jlong;','typedef signed char jbyte;') |
        Set-Content -LiteralPath (Join-Path $include 'jni_md.h') -Encoding ascii

    & $javac --release 11 -cp $AndroidJar -d $classes (Join-Path $androidRoot 'WsaDirectDisplay.java')
    if ($LASTEXITCODE) { throw 'Could not compile the Android display helper.' }
    $jar = Join-Path $work 'DirectDisplay.jar'
    & $java -cp $R8 com.android.tools.r8.D8 --lib $AndroidJar --min-api 34 --output $jar (Join-Path $classes 'WsaDirectDisplay.class')
    if ($LASTEXITCODE) { throw 'Could not build the Android display DEX.' }

    # This helper accepts an optional fifth argument and can start the
    # activity as soon as the virtual display is ready. Keep the capability
    # inside the JAR so copying only the guest binaries preserves it.
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    Add-Type -AssemblyName System.IO.Compression
    $archive=[IO.Compression.ZipFile]::Open($jar,[IO.Compression.ZipArchiveMode]::Update)
    try {
        $feature=$archive.CreateEntry('META-INF/wsa/launch-activity-v1')
        $feature.LastWriteTime=[DateTimeOffset]::new(2000,1,1,0,0,0,[TimeSpan]::Zero)
    } finally { $archive.Dispose() }

    $object = Join-Path $work 'WsaDirectDisplay.o'
    $defines = @()
    $libs = @('libandroid.so','libc.so')
    if ($NativeReader) {
        $defines += '-DWSA_NATIVE_READER'
        $libs += 'libmediandk.so'
    }
    $paths = $libs | ForEach-Object { (Get-Item -LiteralPath (Join-Path $AndroidLibraryDirectory $_)).FullName }
    & (Join-Path $LlvmBin 'clang.exe') --target=aarch64-linux-android34 -std=c17 -O2 -fPIC -ffreestanding -fno-stack-protector -Wall -Wextra -Werror @defines "-I$include" "-I$jdk\include" -c (Join-Path $androidRoot 'WsaDirectDisplay.c') -o $object
    if ($LASTEXITCODE) { throw 'Could not compile the Android ARM64 JNI helper.' }
    $library = Join-Path $work 'libwsadirect.so'
    & (Join-Path $LlvmBin 'ld.lld.exe') -shared --no-undefined -soname libwsadirect.so -o $library $object @paths
    if ($LASTEXITCODE) { throw 'Could not link the Android ARM64 JNI helper.' }
    Copy-Item -LiteralPath $jar,$library -Destination $OutputDirectory
} finally {
    $resolved = (Get-Item -LiteralPath $work).FullName
    if ($resolved -eq $work -and $resolved.StartsWith($tempDir,[StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $resolved -Recurse
    }
}
