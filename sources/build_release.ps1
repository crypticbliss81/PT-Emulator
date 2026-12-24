# Builds the emulator and packs the zip for a GitHub release:
#   build_release.ps1 -Version 0.1   -> sources\build\release\PT-Emulator_0.1.zip
param([Parameter(Mandatory)][ValidatePattern('^\d+(\.\d+)+$')][string]$Version)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
& "$PSScriptRoot\build_windows.ps1"

$llvm = (Get-Item "$PSScriptRoot\toolchain\llvm-mingw-*" | Select-Object -First 1).FullName
$mingw = "$llvm\x86_64-w64-mingw32\share\mingw32"
$readme = [IO.File]::ReadAllText("$PSScriptRoot\release\README.txt").Replace('@VERSION@', $Version)
# Only what is listed here gets into the zip: no settings, firmware or card.
$files = [ordered]@{
    'ptemu.exe'                                = "$root\ptemu.exe"
    'ptemu-headless.exe'                       = "$root\ptemu-headless.exe"
    'LICENSE.txt'                              = "$root\LICENSE"
    'licenses/THIRD-PARTY.txt'                 = "$PSScriptRoot\release\THIRD-PARTY.txt"
    'licenses/LICENSE-LLVM.txt'                = "$llvm\LICENSE.TXT"
    'licenses/LICENSE-mingw-w64-runtime.txt'   = "$mingw\COPYING.MinGW-w64-runtime.txt"
    'licenses/LICENSE-winpthreads.txt'         = "$mingw\COPYING.winpthreads.txt"
}
$out = "$PSScriptRoot\build\release"
New-Item -ItemType Directory -Force $out | Out-Null
$zip = "$out\PT-Emulator_$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
# Not Compress-Archive: in Windows PowerShell it writes folder names with backslashes.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    $folder = "PT-Emulator_$Version"
    foreach ($name in $files.Keys) {
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $files[$name], "$folder/$name")
    }
    $writer = New-Object IO.StreamWriter $archive.CreateEntry("$folder/README.txt").Open()
    $writer.Write($readme)
    $writer.Dispose()
}
finally { $archive.Dispose() }
Write-Output "Built $zip"
