# Records or checks reference results of the headless emulator: screenshots,
# audio and the run report, each as a SHA-256 hash.
#   reference.ps1 -Exe <ptemu-headless.exe> -Record     writes ref\reference.txt
#   reference.ps1 -Exe <ptemu-headless.exe>             compares with it
# Every scenario gets its own copy of a frozen card image, so the firmware's
# writes to the card do not leak into later runs.
param([string]$Exe, [switch]$Record)
$ErrorActionPreference = 'Stop'

# The project root is the folder that holds ptemu.ini, wherever this script sits.
$root = $PSScriptRoot
while ($root -and -not (Test-Path "$root\ptemu.ini")) { $root = Split-Path -Parent $root }
if (-not $root) { throw 'ptemu.ini was not found above the script folder' }
if (-not $Exe) { $Exe = "$root\ptemu-headless.exe" }
$firmware = "$root\firmware\Polyend Tracker CE\PolyendTracker_CE_1.1.1.ptf"
$openTracker = "$root\firmware\OpenTracker\PolyendTrackerOTv228.ptf"
$refFile = "$PSScriptRoot\ref\reference.txt"
$work = "$(Split-Path -Parent $PSScriptRoot)\build\reference"
$frozenCard = "$work\card.vhd"

# name, arguments (without firmware and card), uses card
$scenarios = @(
    @('nocard',      '--ms 6000 --screenshot shot.bmp', $false),
    @('boot',        '--ms 15000 --screenshot shot.bmp', $true),
    @('params',      '--ms 15000 --press 12000:b8 --screenshot shot.bmp', $true),
    @('performance', '--ms 15000 --press 12000:b9 --screenshot shot.bmp', $true),
    @('config',      '--ms 15000 --press 12000:b11 --screenshot shot.bmp', $true),
    @('master',      '--ms 15000 --press 12000:b12 --screenshot shot.bmp', $true),
    @('sampleload',  '--ms 15000 --press 12000:b13 --screenshot shot.bmp', $true),
    @('song',        '--ms 15000 --press 12000:b17 --screenshot shot.bmp', $true),
    @('scale3',      '--ms 15000 --screenshot shot.bmp --scale 3', $true),
    @('play',        '--ms 20000 --press 12000:b23 --press 14000:p26 --turn 16000:3 --wav out.wav', $true),
    @('audioin',     "--ms 16000 --audio-in `"$PSScriptRoot\ref\sine1k.wav`" --press 12000:b16 --wav out.wav --screenshot shot.bmp", $true),
    @('midi',       '--ms 16000 --midi 13000:903C64 --midi 14000:803C00 --press 12000:b23 --wav out.wav', $true),
    @('usb',         '--ms 16000 --usb --usb-midi 13000:903C64 --usb-midi 14000:803C00 --press 12000:b23 --wav out.wav', $true),
    # OpenTracker draws with the FT812 coprocessor and sends the display data by DMA.
    @('ot-boot',     '--ms 15000 --usb --screenshot shot.bmp', $true, $openTracker),
    @('ot-sampleload', '--ms 15000 --press 12000:b13 --screenshot shot.bmp', $true, $openTracker),
    @('ot-play',     '--ms 15000 --press 12000:b23 --screenshot shot.bmp --wav out.wav', $true, $openTracker),
    # The bootloader chip, on a card with OpenTracker in /Firmware: the recessed
    # button (then the power button), and Config > Firmware > Firmware update.
    @('boot-button', '--ms 26000 --bootloader 10000 --hold 12000:300:w --screenshot shot.bmp', 'boot'),
    @('boot-update', '--ms 30000 --press 12000:b11 --press 12600:b31 --press 13000:b31 --press 13400:b31 --press 13800:b31 --press 14200:b31 --press 15000:b7 --press 15800:b7 --press 16600:b7 --press 17400:b7 --screenshot shot.bmp', 'boot')
)

New-Item -ItemType Directory -Force $work | Out-Null
$sourceCard = "$root\sdcard\card.vhd"
if (-not (Test-Path $frozenCard)) { Copy-Item $sourceCard $frozenCard }
# A second frozen card for the bootloader: the system files and OpenTracker in /Firmware
$bootCard = "$work\bootcard.vhd"
if (-not (Test-Path $bootCard)) {
    $content = "$work\bootcard-content"
    if (Test-Path $content) { Remove-Item -Recurse -Force $content }
    New-Item -ItemType Directory "$content\Firmware" -Force | Out-Null
    Copy-Item "$root\sdcard\content\*" $content -Recurse
    Copy-Item $openTracker "$content\Firmware\"
    & $Exe --make-card $content $bootCard 400 | Out-Null
    Remove-Item -Recurse -Force $content
}

# Start all scenarios at once, each in its own folder.
$running = foreach ($s in $scenarios) {
    $dir = "$work\$($s[0])"
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    New-Item -ItemType Directory $dir | Out-Null
    $fw = if ($s.Count -gt 3) { $s[3] } else { $firmware }
    $arguments = "`"$fw`" $($s[1])"
    if ($s[2]) {
        # ($true -eq 'boot' is true in PowerShell, so test the type first)
        Copy-Item $(if ($s[2] -is [string] -and $s[2] -eq 'boot') { $bootCard } else { $frozenCard }) "$dir\card.vhd"
        $arguments += ' --card card.vhd'
    }
    $p = Start-Process -FilePath $Exe -ArgumentList $arguments -WorkingDirectory $dir -NoNewWindow -PassThru `
        -RedirectStandardOutput "$dir\stdout.txt" -RedirectStandardError "$dir\stderr.txt"
    $null = $p.Handle # without an open handle, ExitCode stays empty
    [pscustomobject]@{ Name = $s[0]; Dir = $dir; Process = $p; Card = $s[2] }
}

# The card images are 1 GB each, so several files are hashed at the same time.
Add-Type -TypeDefinition @"
using System; using System.Collections.Concurrent; using System.IO; using System.Security.Cryptography; using System.Threading.Tasks;
public static class FileHashes {
    public static ConcurrentDictionary<string, string> Get(string[] paths, int threads) {
        var result = new ConcurrentDictionary<string, string>();
        Parallel.ForEach(paths, new ParallelOptions { MaxDegreeOfParallelism = threads }, path => {
            using (var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20))
            using (var sha = new SHA256Cng())
                result[path] = BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "");
        });
        return result;
    }
}
"@
$files = @($frozenCard, $bootCard)
foreach ($r in $running) {
    $r.Process.WaitForExit()
    # Host timings differ from run to run; everything else must not.
    $report = Get-Content "$($r.Dir)\stdout.txt" | Where-Object { $_ -notmatch '^emulated ' } |
        ForEach-Object { $_ -replace 'drawn in [0-9.]+ ms', 'drawn' }
    $report | Set-Content "$($r.Dir)\report.txt" -Encoding utf8
    $files += 'report.txt', 'shot.bmp', 'out.wav', 'card.vhd' | ForEach-Object { "$($r.Dir)\$_" } | Where-Object { Test-Path $_ }
}
$hashes = [FileHashes]::Get([string[]]$files, 4)
function Get-Sha([string]$path) { if ($hashes.ContainsKey($path)) { $hashes[$path] } else { 'missing' } }
$lines = @("card $(Get-Sha $frozenCard)", "bootcard $(Get-Sha $bootCard)")
foreach ($r in $running) {
    $lines += "$($r.Name) exit $($r.Process.ExitCode)"
    $lines += "$($r.Name) report $(Get-Sha "$($r.Dir)\report.txt")"
    if (Test-Path "$($r.Dir)\shot.bmp") { $lines += "$($r.Name) shot $(Get-Sha "$($r.Dir)\shot.bmp")" }
    if (Test-Path "$($r.Dir)\out.wav") { $lines += "$($r.Name) wav $(Get-Sha "$($r.Dir)\out.wav")" }
    if ($r.Card) { $lines +="$($r.Name) cardafter $(Get-Sha "$($r.Dir)\card.vhd")" }
}

if ($Record) {
    New-Item -ItemType Directory -Force (Split-Path $refFile) | Out-Null
    $lines | Set-Content $refFile -Encoding ascii
    Write-Output "recorded $($lines.Count) reference values in $refFile"
    exit 0
}
$expected = Get-Content $refFile
$diff = Compare-Object $expected $lines
if ($diff) {
    $diff | ForEach-Object { "{0} {1}" -f $(if ($_.SideIndicator -eq '<=') { 'expected' } else { 'got     ' }), $_.InputObject }
    Write-Output 'REFERENCE MISMATCH'
    exit 1
}
Write-Output "$($lines.Count) reference values, all equal"
