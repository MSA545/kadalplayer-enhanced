param(
    [Parameter(Mandatory = $true, Position = 0)] [string] $InputVideo,
    [Parameter(Mandatory = $true, Position = 1)] [ValidateSet('601', '709', '2020', 'auto')] [string] $Matrix,
    [Parameter(Mandatory = $true, Position = 2)] [ValidateSet('limited', 'full', 'auto')] [string] $Range,
    [Parameter(Position = 3)] [string] $Upscale
)
$probeDir = $PSScriptRoot
$repoRoot = (Resolve-Path (Join-Path $probeDir '..\..')).Path
$ffmpegRoot = (Get-ChildItem (Join-Path $repoRoot 'poc\toolchain\ffmpeg') -Directory |
    Where-Object Name -like 'ffmpeg-*' | Select-Object -First 1).FullName
if (-not $ffmpegRoot) { throw "Bundled FFmpeg directory not found under poc\toolchain\ffmpeg" }
$ffmpegBin = Join-Path $ffmpegRoot 'bin'
$probe = Join-Path $probeDir 'nvdec_present_probe.exe'
if (-not (Test-Path -LiteralPath $probe)) { throw "Build the probe first: $probe" }
foreach ($ptxName in @('nv12_rgba8.ptx', 'nv12_rgb.ptx', 'p016_to_rgba10.ptx', 'p016_to_rgb_float.ptx')) {
    $ptx = Join-Path $probeDir $ptxName
    if (-not (Test-Path -LiteralPath $ptx)) { throw "Compile the CUDA kernel first: $ptx" }
}
if (-not (Get-ChildItem -LiteralPath $ffmpegBin -Filter 'avutil-*.dll' -ErrorAction SilentlyContinue)) { throw "Bundled FFmpeg DLLs are missing: $ffmpegBin" }
$env:PATH = "$ffmpegBin;$env:PATH"
$inputPath = (Resolve-Path -LiteralPath $InputVideo).Path -replace '\\','/'
$probeArgs = @($inputPath, $Matrix, $Range)
if ($Upscale) { $probeArgs += @('--upscale', $Upscale) }
& $probe $probeArgs
exit $LASTEXITCODE
