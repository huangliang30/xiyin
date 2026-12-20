param([string]$Build = (Join-Path $PSScriptRoot '..\build'),[string]$Executable = '戏音.exe')
$ErrorActionPreference = 'Stop'
$resolved = (Resolve-Path -LiteralPath $Build).Path
$exe = Join-Path $resolved $Executable
if (!(Test-Path -LiteralPath $exe)) { throw "Build 戏音.exe first." }
$out = Join-Path $resolved 'visual'
New-Item -Path $out -ItemType Directory -Force | Out-Null
Add-Type -AssemblyName System.Drawing
$variants = @(
    @{ name='home-dark'; route='home'; w=1280; h=800; scale=100; light=$false },
    @{ name='home-light'; route='home'; w=1280; h=800; scale=100; light=$true },
    @{ name='player-dark'; route='player'; w=1280; h=800; scale=100; light=$false },
    @{ name='liked'; route='liked'; w=1280; h=800; scale=100; light=$false },
    @{ name='queue'; route='queue'; w=1280; h=800; scale=100; light=$false },
    @{ name='login'; route='login'; w=1280; h=800; scale=100; light=$false },
    @{ name='narrow-light'; route='home'; w=860; h=560; scale=100; light=$true },
    @{ name='narrow-player'; route='player'; w=860; h=560; scale=100; light=$false },
    @{ name='mid-dpi'; route='home'; w=1000; h=640; scale=150; light=$true },
    @{ name='min-home'; route='home'; w=640; h=460; scale=100; light=$false },
    @{ name='min-player'; route='player'; w=640; h=460; scale=100; light=$false },
    @{ name='min-login'; route='login'; w=640; h=460; scale=100; light=$false },
    @{ name='appearance'; route='appearance'; w=1280; h=800; scale=100; light=$false; material=0; accent='72D8EB' },
    @{ name='frosted'; route='home'; w=1280; h=800; scale=100; light=$false; material=1; accent='72D8EB' },
    @{ name='acrylic'; route='home'; w=1280; h=800; scale=100; light=$false; material=2; accent='72D8EB' },
    @{ name='solid'; route='home'; w=1280; h=800; scale=100; light=$false; material=3; accent='72D8EB' },
    @{ name='min-appearance'; route='appearance'; w=640; h=460; scale=100; light=$false; material=0 },
    @{ name='glass-low'; route='player'; w=1280; h=800; scale=100; light=$false; material=0; transparency=0; refraction=0; gloss=0 },
    @{ name='glass-high'; route='player'; w=1280; h=800; scale=100; light=$false; material=0; transparency=100; refraction=100; gloss=100 },
    @{ name='sidebar-collapsed'; route='home'; w=1280; h=800; scale=100; light=$false; collapse=$true },
    @{ name='sidebar-collapsed-light'; route='home'; w=1280; h=800; scale=100; light=$true; collapse=$true },
    @{ name='hi-dpi'; route='home'; w=1220; h=760; scale=200; light=$false }
)
$seen = @{}
foreach ($v in $variants) {
    $bmp = Join-Path $out ($v.name+'.bmp')
    $png = Join-Path $out ($v.name+'.png')
    $a = @('--demo','--capture',('"'+$bmp+'"'),'--page',$v.route,'--width',$v.w,'--height',$v.h,'--scale',$v.scale)
    if ($v.light) { $a += '--light' }
    if ($v.collapse) { $a += '--sidebar-collapsed' }
    if ($v.ContainsKey('material')) { $a += @('--material',$v.material) }
    foreach ($knob in @('transparency','refraction','gloss')) { if ($v.ContainsKey($knob)) { $a += @("--glass-$knob",$v[$knob]) } }
    if ($v.ContainsKey('accent')) { $a += @('--accent',$v.accent) }
    $proc = Start-Process -FilePath $exe -ArgumentList $a -WindowStyle Hidden -Wait -PassThru
    if ($proc.ExitCode -ne 0 -or !(Test-Path -LiteralPath $bmp)) { throw "$($v.name) capture failed: $($proc.ExitCode)" }
    $img=[Drawing.Bitmap]::new($bmp)
    try {
        if ($img.Width -ne ($v.w * $v.scale / 100) -or $img.Height -ne ($v.h * $v.scale / 100)) { throw "$($v.name) rendered at $($img.Width)x$($img.Height), unexpected size" }
        $colors=@{}
        for ($y=12;$y -lt $img.Height;$y+=31) {
            for ($x=12;$x -lt $img.Width;$x+=37) {
                $colors[$img.GetPixel($x,$y).ToArgb()]=$true
            }
        }
        if ($colors.Count -lt 12) { throw "$($v.name) looks blank or incomplete" }
        $img.Save($png,[Drawing.Imaging.ImageFormat]::Png)
    } finally { $img.Dispose() }
    $hash=(Get-FileHash -LiteralPath $bmp).Hash
    if($seen.ContainsKey($hash)) { throw "$($v.name) matches $($seen[$hash])" }
    $seen[$hash]=$v.name
    "PASS $($v.name) : $png"
}
