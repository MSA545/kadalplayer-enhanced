$ErrorActionPreference = 'Stop'
$d3d = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Set-Location $repo
$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $repo 'poc\toolchain\zig-cache'
$zig = (Get-ChildItem (Join-Path $repo 'poc\toolchain\zig') -Directory |
    Where-Object Name -like 'zig-*' | ForEach-Object { Join-Path $_.FullName 'zig.exe' } |
    Where-Object { Test-Path $_ } | Select-Object -First 1)
if (-not $zig) { throw "no zig-*\zig.exe under poc\toolchain\zig" }
$cuda = if ($env:CUDA_PATH -and (Test-Path $env:CUDA_PATH)) { $env:CUDA_PATH } else {
    (Get-ChildItem (Join-Path $env:ProgramFiles 'NVIDIA GPU Computing Toolkit\CUDA') -Directory -ErrorAction SilentlyContinue |
        Where-Object Name -like 'v*' | Sort-Object Name -Descending | Select-Object -First 1).FullName
}
if (-not $cuda) { throw "no CUDA toolkit found (set CUDA_PATH)" }
$ffmpeg = (Get-ChildItem (Join-Path $repo 'poc\toolchain\ffmpeg') -Directory |
    Where-Object Name -like 'ffmpeg-*' | Select-Object -First 1).FullName
if (-not $ffmpeg) { throw "no ffmpeg-* directory under poc\toolchain\ffmpeg" }
$nvrtcBin = (Get-ChildItem (Join-Path $repo 'poc\toolchain') -Directory |
    Where-Object Name -like 'nvrtc-*' | ForEach-Object { Join-Path $_.FullName 'nvidia\cu13\bin\x86_64' } |
    Where-Object { Test-Path $_ } | Select-Object -First 1)
if (-not $nvrtcBin) { throw "no nvrtc-* package under poc\toolchain" }

# 1) NVRTC PTX compiler tool
& $zig c++ -target x86_64-windows-gnu -std=c++17 -O2 -I (Join-Path $cuda 'include') -L (Join-Path $cuda 'lib\x64') "$d3d\compile_nvrtc.cpp" -lnvrtc -o "$d3d\compile_nvrtc.exe"
if ($LASTEXITCODE -ne 0) { throw "compile_nvrtc build failed: $LASTEXITCODE" }

# 2) CUDA sources -> PTX (PTX 7.0 / compute_75: JIT-loads on every RTX sm_75+ & driver)
$ptxas = Join-Path $cuda 'bin\ptxas.exe'
$ptxCheckCubin = Join-Path $env:TEMP 'kadal_ptx_check.cubin'
foreach ($cu in 'nv12_rgb', 'nv12_rgba8', 'p016_to_rgb_float', 'p016_to_rgba10') {
    & "$d3d\compile_nvrtc.exe" $nvrtcBin (Join-Path $cuda 'include') "$d3d\$cu.cu"
    if ($LASTEXITCODE -ne 0) { throw "NVRTC compile failed: $cu" }
    if (Test-Path $ptxas) {
        & $ptxas --gpu-name=sm_75 -o $ptxCheckCubin "$d3d\$cu.ptx"
        if ($LASTEXITCODE -ne 0) { throw "ptxas validation failed for $cu.ptx" }
    }
}
if (Test-Path $ptxCheckCubin) { Remove-Item -Force $ptxCheckCubin }

# 3) probe
& $zig c++ -target x86_64-windows-gnu -std=c++17 -O2 -municode -I (Join-Path $cuda 'include') -I 'poc\toolchain\nvdec-sdk\include' -I "$ffmpeg\include" -I 'poc\toolchain\ort\include' -I 'poc\toolchain\rtx-video-sdk\include' -L (Join-Path $cuda 'lib\x64') -L "$ffmpeg\lib" -L 'poc\toolchain\gnu-libs' -L 'poc\toolchain\windows-sdk\c\um\x64' -L 'poc\toolchain\windows-sdk\c\ucrt\x64' 'poc\d3d12_cuda\nvdec_present_probe.cpp' -lavformat -lavcodec -lavutil -lswresample -ld3d12 -ldxgi -luuid -lole32 -lmmdevapi -luser32 -lgdi32 -o 'poc\d3d12_cuda\nvdec_present_probe.exe'
if ($LASTEXITCODE -ne 0) { throw "probe build failed: $LASTEXITCODE" }
Write-Host "BUILD_OK"
