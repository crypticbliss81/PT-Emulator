# Draws ptemu.ico: "PTE" in pixel letters above a row of pads in the colors of
# the Tracker's buttons. Run it again after a change here; the build only uses
# the finished ptemu.ico.
#   make_icon.ps1 [-Preview <png>]     the preview shows all sizes on dark and light
param([string]$Preview)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

# Every picture is a whole multiple of one of these grids, so no pixel is blurred.
# '#' letters, 1 to 4 pads, '.' background, ' ' transparent
$grids = @{
    16 = @(
        ' .............. '
        '................'
        '................'
        '.####.####.####.'
        '.##.#..##..##...'
        '.##.#..##..##...'
        '.####..##..###..'
        '.##....##..##...'
        '.##....##..##...'
        '.##....##..####.'
        '................'
        '................'
        '.11..22..33..44.'
        '.11..22..33..44.'
        '................'
        ' .............. ')
    20 = @(
        ' .................. '
        '....................'
        '....................'
        '.#####.######.#####.'
        '.#####.######.#####.'
        '.##.##...##...##....'
        '.##.##...##...##....'
        '.#####...##...####..'
        '.#####...##...####..'
        '.##......##...##....'
        '.##......##...##....'
        '.##......##...#####.'
        '.##......##...#####.'
        '....................'
        '....................'
        '.111..222..333..444.'
        '.111..222..333..444.'
        '.111..222..333..444.'
        '....................'
        ' .................. ')
    24 = @(
        '  ....................  '
        ' ...................... '
        '........................'
        '........................'
        '.######..######..######.'
        '.######..######..######.'
        '.##..##....##....##.....'
        '.##..##....##....##.....'
        '.##..##....##....#####..'
        '.######....##....#####..'
        '.######....##....##.....'
        '.##........##....##.....'
        '.##........##....##.....'
        '.##........##....######.'
        '.##........##....######.'
        '........................'
        '........................'
        '.1111..2222..3333..4444.'
        '.1111..2222..3333..4444.'
        '.1111..2222..3333..4444.'
        '.1111..2222..3333..4444.'
        '........................'
        ' ...................... '
        '  ....................  ')
}
$sizes = [ordered]@{ 16 = 16; 20 = 20; 24 = 24; 32 = 16; 40 = 20; 48 = 24; 64 = 16; 128 = 16; 256 = 16 } # size -> grid
$colors = @{
    '.' = [Drawing.Color]::FromArgb(28, 28, 32)
    '#' = [Drawing.Color]::FromArgb(240, 240, 244)
    '1' = [Drawing.Color]::FromArgb(104, 216, 200)
    '2' = [Drawing.Color]::FromArgb(226, 222, 152)
    '3' = [Drawing.Color]::FromArgb(198, 136, 218)
    '4' = [Drawing.Color]::FromArgb(214, 112, 98)
}

function New-Picture([int]$size, [string[]]$grid) {
    $n = $grid.Count
    foreach ($row in $grid) { if ($row.Length -ne $n) { throw "grid $n has a row of $($row.Length)" } }
    $cell = $size / $n
    $gap = [int][math]::Floor($cell / 8) # large pictures show the single pixels, like an LED matrix
    $bitmap = New-Object Drawing.Bitmap $size, $size, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($bitmap)
    for ($y = 0; $y -lt $n; $y++) {
        for ($x = 0; $x -lt $n; $x++) {
            $c = [string]$grid[$y][$x]
            if ($c -eq ' ') { continue }
            $back = New-Object Drawing.SolidBrush $colors['.']
            $g.FillRectangle($back, $x * $cell, $y * $cell, $cell, $cell)
            $back.Dispose()
            if ($c -eq '.') { continue }
            $brush = New-Object Drawing.SolidBrush $colors[$c]
            $g.FillRectangle($brush, $x * $cell, $y * $cell, $cell - $gap, $cell - $gap)
            $brush.Dispose()
        }
    }
    $g.Dispose()
    $bitmap
}

# One picture as it is stored in the file: PNG for 256, else a bitmap with an AND mask
function Get-ImageBytes([Drawing.Bitmap]$bitmap) {
    $s = $bitmap.Width
    $stream = New-Object IO.MemoryStream
    if ($s -ge 256) {
        $bitmap.Save($stream, [Drawing.Imaging.ImageFormat]::Png)
        return , $stream.ToArray()
    }
    $w = New-Object IO.BinaryWriter $stream
    $w.Write([int]40); $w.Write([int]$s); $w.Write([int]($s * 2)) # height with the mask
    $w.Write([int16]1); $w.Write([int16]32)
    foreach ($v in 0, 0, 0, 0, 0, 0) { $w.Write([int]$v) }
    for ($y = $s - 1; $y -ge 0; $y--) {
        for ($x = 0; $x -lt $s; $x++) { $w.Write([int]$bitmap.GetPixel($x, $y).ToArgb()) }
    }
    $stride = [int][math]::Ceiling($s / 32) * 4
    for ($y = $s - 1; $y -ge 0; $y--) {
        $line = New-Object byte[] $stride
        for ($x = 0; $x -lt $s; $x++) {
            if ($bitmap.GetPixel($x, $y).A -eq 0) { $line[$x -shr 3] = $line[$x -shr 3] -bor (0x80 -shr ($x -band 7)) }
        }
        $w.Write($line)
    }
    $w.Flush()
    , $stream.ToArray()
}

$pictures = @(foreach ($e in $sizes.GetEnumerator()) { New-Picture $e.Key $grids[$e.Value] })
$images = New-Object Collections.Generic.List[byte[]]
foreach ($p in $pictures) { $images.Add((Get-ImageBytes $p)) }

$file = New-Object IO.MemoryStream
$w = New-Object IO.BinaryWriter $file
$w.Write([int16]0); $w.Write([int16]1); $w.Write([int16]$images.Count)
$offset = 6 + 16 * $images.Count
for ($i = 0; $i -lt $images.Count; $i++) {
    $side = [byte]($pictures[$i].Width -band 255) # 0 means 256
    $w.Write($side); $w.Write($side); $w.Write([int16]0)
    $w.Write([int16]1); $w.Write([int16]32); $w.Write([int]$images[$i].Length); $w.Write([int]$offset)
    $offset += $images[$i].Length
}
foreach ($bytes in $images) { $w.Write($bytes) }
$w.Flush()
[IO.File]::WriteAllBytes("$PSScriptRoot\ptemu.ico", $file.ToArray())
Write-Output "Wrote $PSScriptRoot\ptemu.ico, $($file.Length) bytes, $($images.Count) sizes"

if ($Preview) {
    $width = 10
    foreach ($p in $pictures) { $width += $p.Width + 10 }
    $sheet = New-Object Drawing.Bitmap $width, 552
    $g = [Drawing.Graphics]::FromImage($sheet)
    $g.Clear([Drawing.Color]::FromArgb(32, 32, 32))
    $g.FillRectangle([Drawing.Brushes]::White, 0, 276, $width, 276)
    $x = 10
    foreach ($p in $pictures) {
        foreach ($y in 10, 286) { $g.DrawImage($p, (New-Object Drawing.Rectangle $x, $y, $p.Width, $p.Height)) }
        $x += $p.Width + 10
    }
    $g.Dispose()
    $sheet.Save($Preview, [Drawing.Imaging.ImageFormat]::Png)
}
