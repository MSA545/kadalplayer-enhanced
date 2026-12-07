# Native D3D12 + CUDA Playback Probe

Native Windows x64 NVDEC -> CUDA -> D3D12 playback backend for KadalPlayer.

## Architecture

- `nvdec_present_probe.cpp`: FFmpeg demux -> NVDEC hardware decode (H.264/HEVC/VP9/AV1 4:2:0 8-bit NV12 & 10-bit P016) -> CUDA color conversion (`BT.601`/`BT.709`/`BT.2020`, limited/full auto-detected) -> optional ONNX Runtime 1.32 CUDA EP RIFE frame interpolation -> shared D3D12 texture (`R8G8B8A8_UNORM` or `R10G10B10A2_UNORM`) -> optional RTX Video SDK VSR / TrueHDR (`rtx_ngx_wrapper.h`) -> DXGI flip-discard swapchain with letterboxed resize blit + WASAPI audio.
- `nv12_rgba8.cu` / `p016_to_rgba10.cu`: direct NV12->RGBA8 and P016->RGBA10 surface conversion kernels.
- `nv12_rgb.cu` / `p016_to_rgb_float.cu`: RIFE FP32 pack/unpack/copy kernels (`sm_75`, PTX 7.0 validated via `ptxas`).
- `compile_nvrtc.cpp`: NVRTC `.cu -> .ptx` compiler wrapper (auto-discovers NVRTC DLLs, clamps PTX header to 7.0).

## Build

From `KadalPlayer-main/` in PowerShell:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File poc\d3d12_cuda\build_one_frame_probes.ps1
```

## Run

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File poc\d3d12_cuda\run_nvdec_present_probe.ps1 <video> auto auto
```

Direct invocation supports `--rife`, `--upscale <WxH>`, `--truehdr`, and `--live-hdr`.
