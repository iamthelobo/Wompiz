# Draws wompiz.ico: a window being swept down into a taskbar button. Each size is drawn on its own, so small ones stay crisp.
param([string]$Preview)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

function New-Frame([int]$size) {
    $ss = 4  # draw larger, then shrink, for smooth edges
    $big = New-Object Drawing.Bitmap ($size * $ss), ($size * $ss)
    $g = [Drawing.Graphics]::FromImage($big)
    $g.SmoothingMode = 'AntiAlias'
    $g.ScaleTransform($size * $ss / 32, $size * $ss / 32)  # design grid: 32 x 32
    $small = $size -le 24

    # The sheet: a window whose left side sweeps across while the right side barely moves, as in the real effect.
    $p = New-Object Drawing.Drawing2D.GraphicsPath
    $l = 1.0; $r = 27.0; $t = 2.0; $rad = 3.2; $fold = if ($small) { 9.0 } else { 8.4 }
    $p.AddArc($l, $t, $rad * 2, $rad * 2, 180, 90)
    $p.AddArc($r - $rad * 2, $t, $rad * 2, $rad * 2, 270, 90)
    $p.AddLine($r, $t + $rad, $r, $fold)
    $p.AddBezier($r, $fold, 27.2, 17, 31, 20, 31, 30)
    $p.AddLine(31, 30, 25.6, 30)
    $p.AddBezier(25.6, 30, 25, 18, $l, 23, $l, $fold)
    $p.CloseFigure()

    $body = New-Object Drawing.Drawing2D.LinearGradientBrush (New-Object Drawing.PointF 0, 2), (New-Object Drawing.PointF 0, 31), ([Drawing.Color]::White), ([Drawing.Color]::White)
    $mix = New-Object Drawing.Drawing2D.ColorBlend 3
    $mix.Colors = [Drawing.Color]::FromArgb(139, 92, 246), [Drawing.Color]::FromArgb(79, 124, 255), [Drawing.Color]::FromArgb(34, 211, 238)
    $mix.Positions = 0.0, 0.5, 1.0
    $body.InterpolationColors = $mix
    $g.FillPath($body, $p)

    # Title bar
    $g.SetClip($p)
    $bar = $fold - $t
    $g.FillRectangle((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(221, 214, 254))), 0, $t, 32, $bar)
    if (-not $small) {
        $x = 4.0
        foreach ($c in @(139, 92, 246), @(79, 124, 255), @(34, 211, 238)) {
            $g.FillEllipse((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb($c[0], $c[1], $c[2]))), $x, $t + 2.2, 2.0, 2.0)
            $x += 3.1
        }
    }
    $g.Dispose()

    $out = New-Object Drawing.Bitmap $size, $size
    $g = [Drawing.Graphics]::FromImage($out)
    $g.InterpolationMode = 'HighQualityBicubic'
    $g.PixelOffsetMode = 'HighQuality'
    $g.DrawImage($big, (New-Object Drawing.Rectangle 0, 0, $size, $size))
    $g.Dispose(); $big.Dispose()
    $out
}

$frames = foreach ($s in 16, 20, 24, 32, 40, 48, 64, 128, 256) {
    $b = New-Frame $s
    $m = New-Object IO.MemoryStream
    $b.Save($m, [Drawing.Imaging.ImageFormat]::Png)
    [pscustomobject]@{ Size = $s; Bitmap = $b; Data = $m.ToArray() }
}
$w = New-Object IO.BinaryWriter ([IO.File]::Create("$PSScriptRoot\wompiz.ico"))
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$frames.Count)
$offset = 6 + 16 * $frames.Count
foreach ($f in $frames) {
    $w.Write([byte]($f.Size % 256)); $w.Write([byte]($f.Size % 256)); $w.Write([uint16]0)
    $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$f.Data.Length); $w.Write([uint32]$offset)
    $offset += $f.Data.Length
}
foreach ($f in $frames) { $w.Write([byte[]]$f.Data) }
$w.Close()

if ($Preview) {  # contact sheet: real sizes, and small ones enlarged, on dark and light
    $sheet = New-Object Drawing.Bitmap 900, 560
    $g = [Drawing.Graphics]::FromImage($sheet)
    $y = 0
    foreach ($bg in [Drawing.Color]::FromArgb(28, 28, 30), [Drawing.Color]::FromArgb(243, 243, 243)) {
        $g.FillRectangle((New-Object Drawing.SolidBrush $bg), 0, $y, 900, 280)
        $g.DrawImage($frames[8].Bitmap, 10, $y + 12, 256, 256)
        $x = 280; foreach ($f in $frames[0..6]) { $g.DrawImage($f.Bitmap, $x, $y + 12, $f.Size, $f.Size); $x += $f.Size + 12 }
        $g.InterpolationMode = 'NearestNeighbor'; $g.PixelOffsetMode = 'Half'
        $g.DrawImage($frames[0].Bitmap, 290, $y + 95, 160, 160); $g.DrawImage($frames[2].Bitmap, 480, $y + 95, 168, 168); $g.DrawImage($frames[3].Bitmap, 680, $y + 95, 160, 160)
        $g.InterpolationMode = 'HighQualityBicubic'
        $y += 280
    }
    $sheet.Save($Preview)
}
