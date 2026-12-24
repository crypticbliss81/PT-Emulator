# Builds and runs the tests; parts that do not depend on each other run at the same time.
#   run.ps1                 all tests except for the reference results (reference.ps1)
#   run.ps1 -Undefined      also compares the decoder with the LLVM disassembler
param([switch]$Undefined)
$ErrorActionPreference = 'Stop'
$sources = Split-Path -Parent $PSScriptRoot
$bin = (Get-ChildItem "$sources\toolchain\llvm-mingw-*\bin\clang.exe" | Select-Object -First 1).DirectoryName
$src = "$sources\src"
$work = "$sources\build\tests"
New-Item -ItemType Directory -Force $work | Out-Null

function Invoke-Tool([string]$exe, [string[]]$arguments) {
    & "$bin\$exe" @arguments
    if ($LASTEXITCODE -ne 0) { throw "$exe failed" }
}
# An index outside its array ends the program at once instead of reading something by chance.
$flags = '-std=c++23', '-O2', '-Wall', '-Wextra', '-ffp-contract=off', '-fno-strict-aliasing', '-static',
    '-fsanitize=bounds', '-fsanitize-trap=bounds'
$target = '--target=thumbv7em-none-eabihf', '-mcpu=cortex-m4'
$failed = 0

# Runs programs side by side, a few at a time. A job has name, exe and arguments (one
# string), and optionally folder, out and log (files) and card (an image to copy to
# the folder first).
function Invoke-Parallel([object[]]$jobs, [int]$limit = 4) {
    $running = @()
    foreach ($job in $jobs) {
        while (@($running | Where-Object { -not $_.process.HasExited }).Count -ge $limit) { Start-Sleep -Milliseconds 50 }
        if (-not $job.folder) { $job.folder = $work }
        if ($job.card) { Copy-Item $job.card "$($job.folder)\card.vhd" }
        if (-not $job.out) { $job.out = "$work\$($job.name).txt" }
        if (-not $job.log) { $job.log = "$work\$($job.name).log" }
        $job.process = Start-Process $job.exe -ArgumentList $job.arguments -WorkingDirectory $job.folder -NoNewWindow -PassThru `
            -RedirectStandardOutput $job.out -RedirectStandardError $job.log
        $null = $job.process.Handle # keeps the exit code
        $running += $job
    }
    foreach ($job in $jobs) {
        $job.process.WaitForExit()
        $job.exit = $job.process.ExitCode
        if ($job.card) { Remove-Item "$($job.folder)\card.vhd" } # our copy, 1 GB each
    }
}
function New-Folder([string]$path) {
    if (Test-Path $path) { Remove-Item -Recurse -Force $path }
    New-Item -ItemType Directory $path | Out-Null
    $path
}

#---------------------------------------------------------------- build
$core = 'cpu', 'thumb', 'fpu'
$board = $core + ('soc', 'sdhc', 'usb', 'sdcard', 'cardimage', 'ft812', 'ft812_cmd', 'cardfs', 'remote')
$programs = [ordered]@{
    instructions = $core
    exceptions   = $core
    library_test = @('firmware_library')
    writer_test  = $board + ('firmware_probe', 'firmware_writer')
    card_test    = 'sdcard', 'cardimage', 'cardfs'
    disasm_test  = @('disasm')
    debug_test   = $board + ('soc_debug', 'disasm', 'debug')
}
$cxx = "$bin\x86_64-w64-mingw32-clang++.exe"
$objects = New-Folder "$work\obj"
$compile = @($programs.Values | ForEach-Object { $_ } | Sort-Object -Unique | ForEach-Object { @{ name = $_; source = "$src\$_.cpp" } }) +
    @($programs.Keys | ForEach-Object { @{ name = $_; source = "$PSScriptRoot\$_.cpp" } }) | ForEach-Object {
        @{ name = "build_$($_.name)"; exe = $cxx; arguments = "$($flags -join ' ') -c `"$($_.source)`" -o `"$objects\$($_.name).o`"" } }
$link = $programs.Keys | ForEach-Object {
    $o = (@($_) + $programs[$_] | ForEach-Object { "`"$objects\$_.o`"" }) -join ' '
    @{ name = "link_$_"; exe = $cxx; arguments = "$($flags -join ' ') -o `"$work\$_.exe`" $o -lsetupapi -lcfgmgr32" } }
foreach ($step in $compile, $link) {
    Invoke-Parallel $step 6
    foreach ($job in $step) {
        Get-Content $job.log | Where-Object { $_ -notmatch 'argument unused' }
        if ($job.exit) { throw "$($job.name) failed" }
    }
}
& "$work\instructions.exe" --emit "$work\instructions.s"
Invoke-Tool 'clang.exe' ($target + @('-c', "$work\instructions.s", '-o', "$work\instructions.o"))
Invoke-Tool 'llvm-objcopy.exe' @('-O', 'binary', '-j', '.text', "$work\instructions.o", "$work\instructions.bin")

#---------------------------------------------------------------- the disassembler of the debugger against LLVM
$firmwareFolder = "$(Split-Path -Parent $sources)\firmware"
$ce111 = "$firmwareFolder\Polyend Tracker CE\PolyendTracker_CE_1.1.1.ptf"
$ot = "$firmwareFolder\OpenTracker\PolyendTrackerOTv228.ptf"
$listing = "$work\disasm"
New-Item -ItemType Directory -Force $listing | Out-Null
& "$work\disasm_test.exe" --opcodes "$listing\opcodes.bin"
& "$work\disasm_test.exe" --firmware $ce111 "$listing\ce.bin"
& "$work\disasm_test.exe" --firmware $ot "$listing\ot.bin"
$dumps = foreach ($n in 'opcodes', 'ce', 'ot') {
    Invoke-Tool 'llvm-objcopy.exe' @('-I', 'binary', '-O', 'elf32-littlearm', '--rename-section=.data=.text,code', "$listing\$n.bin", "$listing\$n.o")
    @{ name = "dump_$n"; exe = "$bin\llvm-objdump.exe"; out = "$listing\$n.txt"
        arguments = "-D --triple=thumbv7em-none-eabihf --mcpu=cortex-m4 --no-show-raw-insn `"$listing\$n.o`"" }
}
Invoke-Parallel $dumps

#---------------------------------------------------------------- the test programs
$libraryWork = New-Folder "$work\library"
$writerWork = New-Folder "$work\writer"
$tests = @(
    @{ name = 'instructions'; arguments = "--run `"$work\instructions.bin`"" },
    @{ name = 'exceptions'; arguments = '--all' },
    @{ name = 'library_test'; arguments = "`"$libraryWork`" `"$ce111`" `"$ot`"" },
    @{ name = 'writer_test'; arguments = "`"$writerWork`" `"$ce111`" `"$ot`"" },
    @{ name = 'card_test'; arguments = "`"$work\card`"" },
    @{ name = 'disasm_opcodes'; program = 'disasm_test'; arguments = "--compare `"$listing\opcodes.bin`" `"$listing\opcodes.txt`"" },
    @{ name = 'disasm_ce'; program = 'disasm_test'; arguments = "--compare `"$listing\ce.bin`" `"$listing\ce.txt`"" },
    @{ name = 'disasm_ot'; program = 'disasm_test'; arguments = "--compare `"$listing\ot.bin`" `"$listing\ot.txt`"" },
    @{ name = 'debug_ce'; program = 'debug_test'; arguments = "`"$ce111`"" },
    @{ name = 'debug_ot'; program = 'debug_test'; arguments = "`"$ot`"" })
foreach ($test in $tests) { $test.exe = "$work\$(if ($test.program) { $test.program } else { $test.name }).exe" }
Invoke-Parallel $tests
foreach ($test in $tests) {
    Write-Output "$($test.name): $(Get-Content $test.out | Select-Object -Last 1)$(if ($test.exit) { " FAILED (see $($test.out))" })"
    if ($test.exit) { $failed += 1 }
}

#---------------------------------------------------------------- the self-built CE (build_ce.ps1), when there is one
# The commands of remote.h: two dropped samples must land in instrument slots 1 and 2, the
# USB storage command must change the USB device, and the command that ends it
# must bring the normal one back (each is a new USB configuration; the second command waits
# until the Tracker has come back on USB, and it takes the Tracker about 2.5 s to come back
# after it).
# Extended panel: a taller display with --extended; the pattern editor uses all of it (title
# bar at the top), another screen sits in the middle (the top lines stay empty); without it
# the display keeps 800 x 480.
$ce = Get-ChildItem "$sources\build\ce\PolyendTracker_*_EP.ptf" -ErrorAction SilentlyContinue | Select-Object -First 1
$ceCard = "$sources\build\reference\card.vhd"
if ($ce -and (Test-Path $ceCard)) {
    $wav = "$work\Test Tone.wav"
    $rate = 44100; $n = 11025; $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter($ms)
    $bw.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $bw.Write([int](36 + $n * 2)); $bw.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt '))
    $bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]1); $bw.Write([int]$rate); $bw.Write([int]($rate * 2)); $bw.Write([int16]2); $bw.Write([int16]16)
    $bw.Write([Text.Encoding]::ASCII.GetBytes('data')); $bw.Write([int]($n * 2))
    for ($i = 0; $i -lt $n; $i++) { $bw.Write([int16]([math]::Sin(2 * [math]::PI * 440 * $i / $rate) * 12000)) }
    [IO.File]::WriteAllBytes($wav, $ms.ToArray())
    $cases = @(
        @{ name = 'drop'; steps = "--usb --drop `"12000:$wav`" --drop `"12000:$wav`""; ms = 18000 },
        @{ name = 'storage'; steps = '--usb --usb-midi 12000:F07D505401F7'; ms = 14000 },
        @{ name = 'storage off'; steps = '--usb --usb-midi 12000:F07D505401F7 --usb-midi 15500:F07D505403F7'; ms = 20000 },
        @{ name = 'extended pattern'; steps = '--extended 1200 --screenshot shot.bmp'; ms = 12000; height = 592; topEmpty = $false },
        @{ name = 'extended other screen'; steps = '--extended 1200 --press 12000:b11 --screenshot shot.bmp'; ms = 13500; height = 592; topEmpty = $true },
        @{ name = 'extended off'; steps = '--screenshot shot.bmp'; ms = 12000; height = 480; topEmpty = $false })
    foreach ($case in $cases) {
        $case.folder = New-Folder "$work\ce_$($case.name -replace ' ', '_')"
        $case.exe = "$(Split-Path -Parent $sources)\ptemu-headless.exe"
        $case.arguments = "`"$($ce.FullName)`" --ms $($case.ms) --card card.vhd $($case.steps)"
        $case.card = $ceCard
        $case.out = "$($case.folder)\report.txt"
        $case.log = "$($case.folder)\log.txt"
    }
    Invoke-Parallel $cases
    Add-Type -AssemblyName System.Drawing
    $results = foreach ($case in $cases) {
        $log = @(Get-Content $case.log)
        $report = @(Get-Content $case.out)
        $faults = $report[0] -replace '.*, (\d+) faults.*', '$1'
        $configs = @($log | Select-String 'configured (([0-9A-F]{4}:[0-9A-F]{4}).*)')
        $last = if ($configs) { $configs[-1].Matches.Groups[1].Value }
        $ok = switch -regex ($case.name) {
            '^drop$' { @($log -match 'Test Tone.wav is in instrument slot (1|2)$').Count -eq 2 }
            '^storage$' { $configs.Count -eq 3 -and $last -eq '16D0:0E9F, MIDI present' }
            '^storage off$' { $configs.Count -eq 4 -and $last -eq '16D0:0E9F, MIDI present' }
            '^extended' {
                if (Test-Path "$($case.folder)\shot.bmp") {
                    $shot = New-Object System.Drawing.Bitmap "$($case.folder)\shot.bmp"
                    $colors = @{}
                    for ($x = 0; $x -lt $shot.Width; $x += 2) { $colors[$shot.GetPixel($x, 14).ToArgb()] = 1 }
                    $shot.Height -eq $case.height -and (($colors.Count -eq 1) -eq $case.topEmpty)
                    $shot.Dispose()
                } else { $false }
            }
        }
        $ok = $ok -and $faults -eq '0'
        if (-not $ok) { $failed += 1 }
        "$($case.name) $(if ($ok) { 'ok' } else { "FAILED (see $($case.folder))" })"
    }
    Write-Output "Self-built CE $($ce.Name): $($results -join ', ')"
} else {
    Write-Output 'Self-built CE: skipped (build_ce.ps1 and reference.ps1 have not run)'
}
if ($Undefined) {
    & "$work\instructions.exe" --opcodes "$work\opcodes.bin"
    Invoke-Tool 'llvm-objcopy.exe' @('-I', 'binary', '-O', 'elf32-littlearm', '--rename-section=.data=.text,code', "$work\opcodes.bin", "$work\opcodes.o")
    Invoke-Tool 'llvm-objdump.exe' @('-D', '--triple=thumbv7em-none-eabihf', '--mcpu=cortex-m4', '--no-show-raw-insn', "$work\opcodes.o") | Out-File "$work\opcodes.txt" -Encoding ascii
    & "$work\instructions.exe" --undefined "$work\opcodes.txt"
}
if ($failed) { Write-Output 'TESTS FAILED' } else { Write-Output 'all tests passed' }
exit $failed
