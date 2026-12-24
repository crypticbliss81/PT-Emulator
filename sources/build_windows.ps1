# Builds the emulator with the bundled llvm-mingw toolchain.
#   build_windows.ps1                 ptemu.exe (window) and ptemu-headless.exe
#   build_windows.ps1 -DebugBuild     with debug information and interpreter checks
#   build_windows.ps1 -Train <ptf> -Card <image>
#                                     records a new run profile for the optimizer first
param([switch]$DebugBuild, [string]$Train, [string]$Card)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot # the folder with ptemu.exe, above sources
$cxx = Get-ChildItem "$PSScriptRoot\toolchain\llvm-mingw-*\bin\x86_64-w64-mingw32-clang++.exe" | Select-Object -First 1
if (-not $cxx) { throw 'llvm-mingw was not found in the toolchain folder' }
$out = $root # the programs sit next to the firmware and card folders
$obj = "$PSScriptRoot\build\obj"
$profileData = "$PSScriptRoot\ptemu.profdata"
New-Item -ItemType Directory -Force $obj | Out-Null

$common = 'cpu', 'thumb', 'fpu', 'soc', 'sdhc', 'usb', 'sdcard', 'cardimage', 'ft812', 'ft812_cmd', 'cardfs', 'remote', 'soc_debug'
$window = 'gui', 'firmware_library', 'firmware_writer', 'firmware_probe', 'disasm', 'debug', 'gui_debug'
$flags = '-std=c++23', '-Wall', '-Wextra', '-ffp-contract=off', '-fno-strict-aliasing'

# Runs the compiler for several command lines at the same time.
function Invoke-Compiler([Collections.IDictionary]$commands) {
    $limit = [math]::Max(1, [Environment]::ProcessorCount - 2)
    $running = [ordered]@{}
    foreach ($name in $commands.Keys) {
        while (@($running.Values | Where-Object { -not $_.HasExited }).Count -ge $limit) { Start-Sleep -Milliseconds 30 }
        $p = Start-Process $cxx.FullName -ArgumentList $commands[$name] -NoNewWindow -PassThru -RedirectStandardError "$obj\$name.log"
        $null = $p.Handle # keeps the exit code
        $running[$name] = $p
    }
    $failed = @()
    foreach ($name in $running.Keys) {
        $running[$name].WaitForExit()
        Get-Content "$obj\$name.log" | Out-Host
        if ($running[$name].ExitCode -ne 0) { $failed += $name }
    }
    if ($failed) { throw "the compiler failed: $($failed -join ', ')" }
}
function Build-Objects([string[]]$mode, [string[]]$sources) {
    $commands = [ordered]@{}
    foreach ($s in $sources) { $commands[$s] = "$(($flags + $mode) -join ' ') -c `"$PSScriptRoot\src\$s.cpp`" -o `"$obj\$s.o`"" }
    Invoke-Compiler $commands
}
function Get-LinkCommand([string[]]$mode, [string]$name, [string[]]$sources, [string]$libraries) {
    $objects = ($sources | ForEach-Object { "`"$obj\$_.o`"" }) -join ' '
    "$($mode -join ' ') -static -o `"$out\$name`" $objects $libraries"
}

if ($Train) {
    $mode = '-O2', '-flto', '-fprofile-generate'
    Build-Objects $mode (@('main') + $common)
    Invoke-Compiler @{ 'ptemu-train' = Get-LinkCommand $mode 'ptemu-train.exe' (@('main') + $common) '' }
    # The firmware writes to the card, so the training run gets a copy.
    $copy = "$obj\train.vhd"
    Copy-Item $Card $copy
    $env:LLVM_PROFILE_FILE = "$obj\train.profraw"
    & "$out\ptemu-train.exe" $Train --card $copy --usb --ms 20000 --press 9500:b23 --press 13000:b22 --turn 15000:3
    Remove-Item Env:LLVM_PROFILE_FILE
    & (Join-Path $cxx.DirectoryName 'llvm-profdata.exe') merge -o $profileData "$obj\train.profraw"
    if ($LASTEXITCODE -ne 0) { throw 'llvm-profdata failed' }
    Remove-Item $copy, "$obj\train.profraw", "$out\ptemu-train.exe"
}

$mode = if ($DebugBuild) { '-O1', '-g', '-DPTEMU_CHECK' } else { '-O2', '-flto' }
if (-not $DebugBuild -and (Test-Path $profileData)) {
    $mode += "`"-fprofile-use=$profileData`"", '-Wno-profile-instr-out-of-date', '-Wno-profile-instr-unprofiled'
}
Build-Objects $mode (@('main') + $common + $window)
# The icon of both programs (drawn by res\make_icon.ps1)
& (Join-Path $cxx.DirectoryName 'x86_64-w64-mingw32-windres.exe') -I "$PSScriptRoot\res" "$PSScriptRoot\res\ptemu.rc" -O coff -o "$obj\resources.o"
if ($LASTEXITCODE -ne 0) { throw 'windres failed' }
Invoke-Compiler ([ordered]@{
        'ptemu-headless' = Get-LinkCommand $mode 'ptemu-headless.exe' (@('main') + $common + 'resources') ''
        'ptemu'          = Get-LinkCommand $mode 'ptemu.exe' ($window + $common + 'resources') '-mwindows -lwinmm -lcomdlg32 -lgdi32 -lgdiplus -lshell32 -lsetupapi -lcfgmgr32' })
Write-Output "Built $out\ptemu-headless.exe and ptemu.exe"
