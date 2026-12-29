# SPDX-License-Identifier: GPL-3.0-only
# Draws the frame-blood drop icon (#DC1F3A on a transparent ground) into app.ico
# with 16, 20, 24, 32, 40, 48, 64 and 256 px images, and writes a preview PNG.
# Run from any directory: pwsh -File tools/make_icon.ps1
param(
    [string]$Out = (Join-Path (Split-Path -Parent $PSScriptRoot) "app.ico"),
    [string]$Preview = (Join-Path $env:TEMP "opencode\fb-icon-preview.png")
)
Add-Type -AssemblyName System.Drawing
$ErrorActionPreference = "Stop"
$sizes = @(16, 20, 24, 32, 40, 48, 64, 256)
$rgb = [System.Drawing.Color]::FromArgb(255, 220, 31, 58)

function New-Graphics([System.Drawing.Bitmap]$bmp) {
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    return $g
}

function Get-DropPath([single]$size, [single]$marginFrac) {
    # Mockup path in a 34x34 viewBox: M17 7 c3.9 4.5 6 7.5 6 10.6
    # a6 6 0 0 1 -12 0 C11 14.5 13.1 11.5 17 7 z
    # Drop bounds are x 11..23 (width 12), y 7..23.6 (height 16.6).
    $dropW = 12.0
    $dropH = 16.6
    $margin = $size * $marginFrac
    $avail = $size - 2.0 * $margin
    $scale = [Math]::Min($avail / $dropW, $avail / $dropH)
    $tx = ($size - $dropW * $scale) / 2.0 - 11.0 * $scale
    $ty = ($size - $dropH * $scale) / 2.0 - 7.0 * $scale
    $p = New-Object System.Drawing.Drawing2D.GraphicsPath
    $p.AddBezier(
        [single](17.0 * $scale + $tx), [single](7.0 * $scale + $ty),
        [single](20.9 * $scale + $tx), [single](11.5 * $scale + $ty),
        [single](23.0 * $scale + $tx), [single](14.5 * $scale + $ty),
        [single](23.0 * $scale + $tx), [single](17.6 * $scale + $ty))
    $p.AddArc(
        [single](11.0 * $scale + $tx), [single](11.6 * $scale + $ty),
        [single](12.0 * $scale), [single](12.0 * $scale),
        0.0, 180.0)
    $p.AddBezier(
        [single](11.0 * $scale + $tx), [single](17.6 * $scale + $ty),
        [single](11.0 * $scale + $tx), [single](14.5 * $scale + $ty),
        [single](13.1 * $scale + $tx), [single](11.5 * $scale + $ty),
        [single](17.0 * $scale + $tx), [single](7.0 * $scale + $ty))
    $p.CloseFigure()
    return $p
}

function New-IconBitmap([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = New-Graphics $bmp
    $path = Get-DropPath ([single]$size) 0.08
    $brush = New-Object System.Drawing.SolidBrush $rgb
    $g.FillPath($brush, $path)
    $brush.Dispose()
    $path.Dispose()
    $g.Dispose()
    return $bmp
}

function Get-BmpBytes([System.Drawing.Bitmap]$bmp) {
    $rect = New-Object System.Drawing.Rectangle 0, 0, $bmp.Width, $bmp.Height
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                          [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $stride = $data.Stride
        $raw = New-Object byte[] ($stride * $bmp.Height)
        [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $raw, 0, $raw.Length)
    } finally {
        $bmp.UnlockBits($data)
    }
    return @{ raw = $raw; stride = $stride }
}

function Get-DibEntry([System.Drawing.Bitmap]$bmp) {
    $size = $bmp.Width
    $b = Get-BmpBytes $bmp
    $xorSize = $size * $size * 4
    $andStride = [int]([Math]::Ceiling($size / 32.0) * 4)
    $andSize = $andStride * $size
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter $ms
    # BITMAPINFOHEADER
    $bw.Write([uint32]40)
    $bw.Write([int32]$size)
    $bw.Write([int32]($size * 2))
    $bw.Write([uint16]1)
    $bw.Write([uint16]32)
    $bw.Write([uint32]0)
    $bw.Write([uint32]($xorSize + $andSize))
    $bw.Write([int32]0)
    $bw.Write([int32]0)
    $bw.Write([uint32]0)
    $bw.Write([uint32]0)
    # XOR bitmap, bottom-up BGRA
    $row = New-Object byte[] ($size * 4)
    for ($y = $size - 1; $y -ge 0; $y--) {
        [Array]::Copy($b.raw, $y * $b.stride, $row, 0, $size * 4)
        $bw.Write($row)
    }
    # AND mask, all zero (alpha carries the shape)
    $zeros = New-Object byte[] $andSize
    $bw.Write($zeros)
    $bw.Flush()
    return $ms.ToArray()
}

function Get-PngEntry([System.Drawing.Bitmap]$bmp) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    return $ms.ToArray()
}

$images = @()
$bitmaps = @{}
foreach ($size in $sizes) {
    $bmp = New-IconBitmap $size
    $bitmaps[$size] = $bmp
    if ($size -ge 256) {
        $images += ,@($size, (Get-PngEntry $bmp))
    } else {
        $images += ,@($size, (Get-DibEntry $bmp))
    }
}

$fs = [System.IO.File]::Create($Out)
$w = New-Object System.IO.BinaryWriter $fs
$w.Write([uint16]0)
$w.Write([uint16]1)
$w.Write([uint16]$images.Count)
$offset = 6 + 16 * $images.Count
foreach ($img in $images) {
    $size = $img[0]
    $bytes = $img[1]
    $dim = if ($size -ge 256) { 0 } else { $size }
    $w.Write([byte]$dim)
    $w.Write([byte]$dim)
    $w.Write([byte]0)
    $w.Write([byte]0)
    $w.Write([uint16]1)
    $w.Write([uint16]32)
    $w.Write([uint32]$bytes.Length)
    $w.Write([uint32]$offset)
    $offset += $bytes.Length
}
foreach ($img in $images) {
    $w.Write([byte[]]$img[1])
}
$w.Flush()
$fs.Close()

# Preview: 16, 32 and 256 on dark and light grounds at native size.
$panelW = 320
$panelH = 360
$pv = New-Object System.Drawing.Bitmap ($panelW * 2), $panelH
$pg = [System.Drawing.Graphics]::FromImage($pv)
$pg.Clear([System.Drawing.Color]::FromArgb(10, 10, 10))
$pg.FillRectangle((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(242, 242, 242))), $panelW, 0, $panelW, $panelH)
$pg.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
$pg.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
for ($panel = 0; $panel -lt 2; $panel++) {
    $ox = $panel * $panelW
    $pg.DrawImageUnscaled($bitmaps[256], $ox + 32, 12)
    $pg.DrawImageUnscaled($bitmaps[32], $ox + 32, 292)
    $pg.DrawImageUnscaled($bitmaps[16], $ox + 96, 300)
}
$pg.Dispose()
$previewDir = Split-Path -Parent $Preview
if ($previewDir -and -not (Test-Path $previewDir)) {
    New-Item -ItemType Directory -Path $previewDir | Out-Null
}
$pv.Save($Preview, [System.Drawing.Imaging.ImageFormat]::Png)
foreach ($bmp in $bitmaps.Values) { $bmp.Dispose() }
$pv.Dispose()
Write-Output "wrote $Out ($((Get-Item $Out).Length) bytes)"
Write-Output "wrote $Preview"
