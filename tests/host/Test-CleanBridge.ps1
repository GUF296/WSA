$ErrorActionPreference = 'Stop'
$testRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$sourceRoot = [IO.Path]::GetFullPath((Join-Path $testRoot '..\..\src\host'))
Add-Type -Path @(
    (Join-Path $sourceRoot 'WsaGfxstream.cs'),
    (Join-Path $sourceRoot 'WsaGfxstreamBridge.cs'),
    (Join-Path $sourceRoot 'WsaDirectFrame.cs'),
    (Join-Path $sourceRoot 'PianoGunyahClient.cs'),
    (Join-Path $sourceRoot 'Program.cs'))
$type = [WsaGraphicsProbe].GetNestedType('NativePixelBuffer', [Reflection.BindingFlags]'NonPublic')
if (!$type) { throw 'NativePixelBuffer is missing' }
$buffer = [Activator]::CreateInstance($type)
try {
    $type.GetMethod('Ensure').Invoke($buffer, @(4096)) | Out-Null
    if ($type.GetProperty('Address').GetValue($buffer).ToInt64() -eq 0) { throw 'Native buffer has no address' }
    if ([int]$type.GetProperty('PixelCapacity').GetValue($buffer) -ne 4096) { throw 'Native buffer capacity mismatch' }
    $type.GetMethod('SetToken').Invoke($buffer, @([uint32]0x47505531)) | Out-Null
} finally {
    $type.GetMethod('Dispose').Invoke($buffer, $null) | Out-Null
}
'HOST_LAYOUT_COMPILE_AND_BUFFER_SMOKE_OK'
