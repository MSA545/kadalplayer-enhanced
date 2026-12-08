# I7 — PTX .version clamped to 7.0 at build time

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/compile_nvrtc.cpp:110-118` — finds the PTX `.version ` line and replaces it with `.version 7.0`.

## Why
- NVRTC stamps the toolkit PTX ISA version (e.g., 9.1 for CUDA 13.1), which blocks older drivers; the clamp to 7.0 is a validated compatibility hack (comment: validated by ptxas). Build tool only — runtime loads the emitted `.ptx`.

## Fix direction (only if ever needed)
- None required.
