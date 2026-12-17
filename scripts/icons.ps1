# Rebuild the application and status artwork. Requires System.Drawing on Windows.
using namespace System.Drawing
using namespace System.Drawing.Drawing2D
using namespace System.Drawing.Imaging
using namespace System.IO
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$root = Split-Path -Parent $PSScriptRoot
$assets = Join-Path $root 'src\Btwu.Agent\Assets'
$palette = [ordered]@{
    KineWinUnlock = '#365AE6'
    Ready         = '#008765'
    Free          = '#8044CE'
    Waiting       = '#2868C8'
    Paused        = '#657287'
    Attention     = '#CD650B'
}
function New-RoundedBox([float]$x,[float]$y,[float]$w,[float]$h,[float]$r) {
    $p = [GraphicsPath]::new()
    $d = $r * 2
    $p.AddArc($x,$y,$d,$d,180,90)
    $p.AddArc(($x+$w-$d),$y,$d,$d,270,90)
    $p.AddArc(($x+$w-$d),($y+$h-$d),$d,$d,0,90)
    $p.AddArc($x,($y+$h-$d),$d,$d,90,90)
    $p.CloseFigure()
    return $p
}
function New-Symbol([string]$state,[int]$size) {
    $large = [Bitmap]::new(512,512)
    $g = [Graphics]::FromImage($large)
    $g.SmoothingMode = [SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [PixelOffsetMode]::Half
    $g.ScaleTransform(16,16)
    $brush = [SolidBrush]::new([ColorTranslator]::FromHtml($palette[$state]))
    $box = New-RoundedBox 0.5 0.5 31 31 5
    $g.FillPath($brush,$box)
    $box.Dispose()
    $white = [Brushes]::White
    if ($state -eq 'Paused') {
        foreach ($x in @(10,18)) {
            $bar = New-RoundedBox $x 9 4 14 1.2
            $g.FillPath($white,$bar)
            $bar.Dispose()
        }
    } elseif ($state -eq 'Attention') {
        $bar = New-RoundedBox 14 7 4 11.5 1.9
        $g.FillPath($white,$bar)
        $bar.Dispose()
        $g.FillEllipse($white,[RectangleF]::new(13.85,20.7,4.3,4.3))
    } else {
        # Use the floating-point overloads throughout. Integer rounding at the
        # right arc endpoint leaves a visible step in the closed shackle.
        $pen = [Pen]::new([Color]::White,2.7)
        $pen.EndCap = [LineCap]::Round
        $shackle = [GraphicsPath]::new()
        $arch = [RectangleF]::new(11.75,7.25,8.5,8.5)
        $mid = $arch.Y + $arch.Height / 2
        $shackle.AddLine([PointF]::new($arch.Left,17),[PointF]::new($arch.Left,$mid))
        $shackle.AddArc($arch,180,180)
        if ($state -eq 'Waiting') {
            $shackle.AddLine([PointF]::new($arch.Right,$mid),[PointF]::new($arch.Right,17))
        }
        $g.DrawPath($pen,$shackle)
        $shackle.Dispose()
        $pen.Dispose()
        $body = New-RoundedBox 7.75 15.5 16.5 10.5 2.25
        $g.FillPath($white,$body)
        $body.Dispose()
        if ($state -eq 'Free') {
            $g.FillPolygon($brush,[PointF[]]@(
                [PointF]::new(16,16.25),[PointF]::new(17.35,19.4),[PointF]::new(20.5,20.75),
                [PointF]::new(17.35,22.1),[PointF]::new(16,25.25),[PointF]::new(14.65,22.1),
                [PointF]::new(11.5,20.75),[PointF]::new(14.65,19.4)))
        } else {
            $slot = New-RoundedBox 14.75 19.75 2.5 4 1.25
            $g.FillPath($brush,$slot)
            $g.FillEllipse($brush,[RectangleF]::new(14,18,4,4))
            $slot.Dispose()
        }
    }
    $brush.Dispose()
    $g.Dispose()
    $image = [Bitmap]::new($size,$size)
    $g = [Graphics]::FromImage($image)
    $g.InterpolationMode = [InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [PixelOffsetMode]::Half
    $g.DrawImage($large,0,0,$size,$size)
    $g.Dispose()
    $large.Dispose()
    return $image
}

foreach ($state in $palette.Keys) {
    $sizes = @(16,20,24,32,40,48,64,96,128,256)
    $output = [MemoryStream]::new()
    $writer = [BinaryWriter]::new($output)
    $writer.Write([uint16]0)
    $writer.Write([uint16]1)
    $writer.Write([uint16]$sizes.Count)
    $offset = 6 + 16 * $sizes.Count
    $frames = foreach ($size in $sizes) {
        $bitmap = New-Symbol $state $size
        $png = [MemoryStream]::new()
        $bitmap.Save($png,[ImageFormat]::Png)
        $bitmap.Dispose()
        $writer.Write([byte]($size % 256))
        $writer.Write([byte]($size % 256))
        $writer.Write([uint16]0)
        $writer.Write([uint16]1)
        $writer.Write([uint16]32)
        $writer.Write([uint32]$png.Length)
        $writer.Write([uint32]$offset)
        $offset += $png.Length
        $png
    }
    foreach ($frame in $frames) { $writer.Write($frame.ToArray()); $frame.Dispose() }
    [File]::WriteAllBytes((Join-Path $assets "$state.ico"),$output.ToArray())
    $writer.Dispose()
    $output.Dispose()
}
