# Regenerate the NeteaseMusic placeholder wordmark: a simple original "N" outline.
# The renderer strokes closed contours only, so this writes a single 10-point contour.
$ErrorActionPreference = 'Stop'
$dest = Join-Path (Split-Path $PSScriptRoot) 'src\brand_wordmark_data.hpp'
$lines = @(
    '#pragma once',
    '// Generated for NeteaseMusic brand wordmark (simple original N outline).',
    '// Normalized to ink height; kept in the same contour format as the renderer expects.',
    'namespace music::brand::wordmark {',
    'inline constexpr float aspect = 0.7200f;',
    'inline constexpr float outline[][2] = {',
    '    {0.0000f,1.0000f},',
    '    {0.0000f,0.0000f},',
    '    {0.1600f,0.0000f},',
    '    {0.5600f,0.6200f},',
    '    {0.5600f,0.0000f},',
    '    {0.7200f,0.0000f},',
    '    {0.7200f,1.0000f},',
    '    {0.5600f,1.0000f},',
    '    {0.1600f,0.3800f},',
    '    {0.1600f,1.0000f},',
    '};',
    'inline constexpr int contours[] = {10};',
    '}'
)
[System.IO.File]::WriteAllText($dest, ($lines -join "`n") + "`n")
Write-Output ("wrote " + $dest)
