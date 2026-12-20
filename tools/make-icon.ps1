# Regenerate the NeteaseMusic placeholder icon: a simple original red rounded square with a white N.
# Run on Windows PowerShell: powershell -File tools/make-icon.ps1
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$sizes = 16,24,32,48,64,128,256
$pngs = New-Object System.Collections.Generic.List[byte[]]
foreach ($s in $sizes) {
    $bmp = New-Object System.Drawing.Bitmap($s, $s, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)
    $r = [single]($s * 0.22)
    $d = [single]($r * 2)
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $path.AddArc(0, 0, $d, $d, 180, 90)
    $path.AddArc($s - $d, 0, $d, $d, 270, 90)
    $path.AddArc($s - $d, $s - $d, $d, $d, 0, 90)
    $path.AddArc(0, $s - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    $brush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(255, 200, 34, 38))
    $g.FillPath($brush, $path)
    $w = [single][Math]::Max(1.0, $s * 0.13)
    $pen = New-Object System.Drawing.Pen([System.Drawing.Color]::White, $w)
    $pen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $pen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $g.DrawLine($pen, [single]($s * 0.30), [single]($s * 0.72), [single]($s * 0.30), [single]($s * 0.28))
    $g.DrawLine($pen, [single]($s * 0.70), [single]($s * 0.72), [single]($s * 0.70), [single]($s * 0.28))
    $g.DrawLine($pen, [single]($s * 0.30), [single]($s * 0.72), [single]($s * 0.70), [single]($s * 0.28))
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $pngs.Add($ms.ToArray())
    $g.Dispose(); $bmp.Dispose(); $brush.Dispose(); $pen.Dispose(); $path.Dispose(); $ms.Dispose()
}
$dest = Join-Path (Split-Path $PSScriptRoot) 'assets\NeteaseMusic.ico'
$stream = New-Object System.IO.MemoryStream
$writer = New-Object System.IO.BinaryWriter($stream)
$writer.Write([uint16]0); $writer.Write([uint16]1); $writer.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $s = $sizes[$i]
    if ($s -ge 256) { $dim = [byte]0 } else { $dim = [byte]$s }
    $writer.Write($dim); $writer.Write($dim); $writer.Write([byte]0); $writer.Write([byte]0)
    $writer.Write([uint16]1); $writer.Write([uint16]32)
    $writer.Write([uint32]$pngs[$i].Length); $writer.Write([uint32]$offset)
    $offset += $pngs[$i].Length
}
foreach ($p in $pngs) { $writer.Write($p) }
[System.IO.File]::WriteAllBytes($dest, $stream.ToArray())
$writer.Dispose(); $stream.Dispose()
Write-Output ("wrote " + $dest)
