# SPDX-License-Identifier: GPL-3.0-only
# Draws the first simple red-and-black frame-blood icon (32x32) into app.ico.
# A better icon comes later. Run from any directory: pwsh -File tools/make_icon.ps1
param([string]$Out = (Join-Path (Split-Path -Parent $PSScriptRoot) "app.ico"))
Add-Type -AssemblyName System.Drawing
$size = 32
$bmp = New-Object System.Drawing.Bitmap $size, $size
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
$g.Clear([System.Drawing.Color]::FromArgb(11, 11, 12))
$red = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(229, 56, 59))
$dark = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(139, 0, 0))
$g.FillEllipse($red, 6, 3, 20, 26)
$g.FillEllipse($dark, 11, 9, 10, 16)
$g.Dispose()
$hicon = $bmp.GetHicon()
$icon = [System.Drawing.Icon]::FromHandle($hicon)
$fs = [System.IO.File]::Create($Out)
$icon.Save($fs)
$fs.Close()
Write-Output "wrote $Out ($((Get-Item $Out).Length) bytes)"
