param()

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Add-Type -AssemblyName System.Drawing
[xml]$svg = Get-Content -LiteralPath (Join-Path $root 'resources\app.svg') -Raw
$sizes = @(16, 20, 24, 32, 40, 48, 64, 128, 256)
$frames = @()
$previewDirectory = Join-Path $root 'out\icon-preview'
New-Item -ItemType Directory -Force -Path $previewDirectory | Out-Null

foreach ($size in $sizes) {
    $bitmap = [System.Drawing.Bitmap]::new($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    try {
        $graphics.Clear([System.Drawing.Color]::Transparent)
        $graphics.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
        $graphics.ScaleTransform($size / 256.0, $size / 256.0)
        # Draw the clipboard silhouette first, then the angular X on its face.
        foreach ($rect in $svg.svg.rect) {
            [float]$x = $rect.x
            [float]$y = $rect.y
            [float]$width = $rect.width
            [float]$height = $rect.height
            [float]$diameter = [float]$rect.rx * 2
            $shape = [System.Drawing.Drawing2D.GraphicsPath]::new()
            $brush = [System.Drawing.SolidBrush]::new([System.Drawing.ColorTranslator]::FromHtml($rect.fill))
            try {
                $shape.AddArc($x, $y, $diameter, $diameter, 180, 90)
                $shape.AddArc($x + $width - $diameter, $y, $diameter, $diameter, 270, 90)
                $shape.AddArc($x + $width - $diameter, $y + $height - $diameter, $diameter, $diameter, 0, 90)
                $shape.AddArc($x, $y + $height - $diameter, $diameter, $diameter, 90, 90)
                $shape.CloseFigure()
                $graphics.FillPath($brush, $shape)
            }
            finally { $shape.Dispose(); $brush.Dispose() }
        }
        $points = foreach ($pair in $svg.svg.polygon.points.Split(' ')) {
            $x, $y = $pair.Split(',')
            [System.Drawing.PointF]::new([float]$x, [float]$y)
        }
        $brush = [System.Drawing.SolidBrush]::new([System.Drawing.ColorTranslator]::FromHtml($svg.svg.polygon.fill))
        try { $graphics.FillPolygon($brush, [System.Drawing.PointF[]]$points) }
        finally { $brush.Dispose() }
        $stream = [System.IO.MemoryStream]::new()
        try {
            $bitmap.Save($stream, [System.Drawing.Imaging.ImageFormat]::Png)
            $frames += ,($stream.ToArray())
        }
        finally { $stream.Dispose() }
        if ($size -eq 256) {
            $bitmap.Save((Join-Path $previewDirectory 'app.png'), [System.Drawing.Imaging.ImageFormat]::Png)
        }
    }
    finally { $graphics.Dispose(); $bitmap.Dispose() }
}

$output = [System.IO.BinaryWriter]::new([System.IO.File]::Create((Join-Path $root 'resources\app.ico')))
try {
    $output.Write([ushort]0)
    $output.Write([ushort]1)
    $output.Write([ushort]$sizes.Length)
    [uint32]$offset = 6 + 16 * $sizes.Length
    for ($index = 0; $index -lt $sizes.Length; ++$index) {
        [byte]$dimension = if ($sizes[$index] -eq 256) { 0 } else { $sizes[$index] }
        $output.Write($dimension)
        $output.Write($dimension)
        $output.Write([byte]0)
        $output.Write([byte]0)
        $output.Write([ushort]1)
        $output.Write([ushort]32)
        $output.Write([uint32]$frames[$index].Length)
        $output.Write($offset)
        $offset += $frames[$index].Length
    }
    foreach ($frame in $frames) { $output.Write([byte[]]$frame) }
}
finally { $output.Dispose() }
Write-Output 'Generated resources/app.ico (16-256px) from resources/app.svg.'
