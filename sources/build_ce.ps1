# Builds the Community Edition for the Original Tracker from sources\tracker-ce-main
# with its own makefiles, on Windows without WSL or MSYS:
#   GNU Arm Embedded Toolchain 10.3-2021.10   toolchain\gcc-arm-none-eabi-10.3-2021.10
#   BusyBox-w32 (sh, find, cp, rm, mkdir ...) toolchain\busybox
#   mingw32-make from llvm-mingw              toolchain\llvm-mingw-*
#   build_ce.ps1            -> sources\build\ce\PolyendTracker_CE_<version>.ptf
#   build_ce.ps1 -Clean     builds everything again
param([switch]$Clean)
$ErrorActionPreference = 'Stop'
$tc = "$PSScriptRoot\toolchain"
$gcc = "$tc\gcc-arm-none-eabi-10.3-2021.10\bin"
$busybox = "$tc\busybox"
$make = Get-ChildItem "$tc\llvm-mingw-*\bin\mingw32-make.exe" | Select-Object -First 1
$ce = "$PSScriptRoot\tracker-ce-main"
foreach ($need in "$gcc\arm-none-eabi-gcc.exe", "$busybox\busybox.exe", $make.FullName) {
    if (-not (Test-Path $need)) { throw "missing: $need" }
}
# The makefiles call Unix tools by name; BusyBox provides them as links.
if (-not (Test-Path "$busybox\bin\sh.exe")) {
    New-Item -ItemType Directory -Force "$busybox\bin" | Out-Null
    & "$busybox\busybox.exe" --install "$busybox\bin"
}
# BusyBox first: Windows has a find.exe of its own that does something else.
$env:PATH = "$busybox\bin;$gcc;$($make.DirectoryName);$env:SystemRoot\System32"
$toolchain = ($gcc -replace '\\', '/') + '/arm-none-eabi-'
$jobs = [Environment]::ProcessorCount
if ($Clean) {
    & $make.FullName -C $ce clean TOOLCHAIN=$toolchain | Out-Host
}
& $make.FullName -C $ce original TOOLCHAIN=$toolchain NPROC=$jobs
if ($LASTEXITCODE -ne 0) { throw 'the CE build failed' }
$out = "$PSScriptRoot\build\ce"
New-Item -ItemType Directory -Force $out | Out-Null
$ptf = Get-ChildItem "$ce\build\PolyendTracker_*.ptf" | Sort-Object LastWriteTime | Select-Object -Last 1
# "_EP" (extended panel and commands for the PT Emulator) keeps it apart from an official CE of the same version.
# The bootloader takes names of at most 31 characters.
$name = $ptf.BaseName + '_EP.ptf'
if ($name.Length -gt 31) { throw "$name is longer than the 31 characters the bootloader takes" }
Copy-Item $ptf.FullName "$out\$name" -Force
Write-Output "Built $out\$name"
