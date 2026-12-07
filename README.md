# KadalPlayer Enhanced

Windows video player with real-time GPU frame generation (RIFE) and upscaling. Runs a native D3D12/CUDA pipeline (`NVDEC -> CUDA -> D3D12`) with an mpv + VapourSynth fallback.

## Features

- **Native D3D12 backend** (NVIDIA RTX):
  - H.264 8-bit, HEVC / VP9 / AV1 8-bit & 10-bit (4:2:0) hardware decode via NVDEC
  - **RIFE 2x / 4x** frame interpolation (ONNX Runtime 1.32 CUDA EP)
  - **RTX Video Super Resolution (VSR)** upscaling
  - **HDR10 passthrough**, **ST.2084 -> BT.709** tone-mapping on SDR displays, and **RTX TrueHDR** for SDR sources on HDR displays
  - **WASAPI** audio master clock
- **mpv fallback**: RIFE 2x / 4x / 6x (TensorRT) + Anime4K shaders (no RTX VSR / HDR).

## Requirements

- Windows 10/11 x64
- Python 3.11+ (with `tkinter`)
- NVIDIA RTX GPU (`sm_75`+, RTX 20 series or newer; RTX 40+ recommended for VSR/TrueHDR)

## Quick Start (Release Build)

1. Download `kadalplayer-beta-simplev06.zip` from [Releases](https://github.com/MSA545/kadalplayer-enhanced/releases) and extract it anywhere.
2. Run one-time setup to download mpv, VapourSynth, RIFE model, and shaders (~3.4 GB, SHA-256 verified):
   ```powershell
   python setup.py
   ```
3. Launch the player:
   ```powershell
   python kadal.py
   ```
   Or double-click `KadalPlayer.pyw`.

## Controls (Native Window)

- `Left` / `Right` — seek 5s
- `Space` — pause / resume
- Resize window — aspect-ratio preserved (letterboxed)

## Building the Native Probe from Source

Requires Zig (`zig c++`), CUDA NVRTC, FFmpeg shared headers/libs, and ONNX Runtime 1.32 headers under `poc/toolchain/`:

```powershell
powershell -ExecutionPolicy Bypass -File poc/d3d12_cuda/build_one_frame_probes.ps1
```

## Layout

- `kadal.py` / `KadalPlayer.pyw` — entry points
- `setup.py` — dependency installer & probe verifier
- `kadal_player/` — GUI, pipeline, per-monitor HDR detection, setup logic
- `poc/d3d12_cuda/` — native D3D12/NVDEC/CUDA probe (`nvdec_present_probe.cpp`, CUDA `.cu` kernels, RTX NGX & RIFE headers)
- `tools/` — `smoke_probe.py`, `nvidia_overlay.py`, `test_kadal.py`, `run_bench.py`
