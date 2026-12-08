# I5 — cudnn preload failure non-fatal

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/probe_rife.h:78-79` — `LoadLibraryW(cudnn64_9.dll)`; on failure only `fprintf` to stderr, init continues.

## Why
- ORT can load `cudnn64_9.dll` itself via the DLL dir; if it is truly missing, the first RunAsync fails (logged). Bounded, self-diagnosing.

## Fix direction (only if ever needed)
- None required.
