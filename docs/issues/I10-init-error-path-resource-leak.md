# I10 — init error paths don't free all prior resources

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/probe_rife.h:39-174` — `initRife` returns false at many points without releasing already-allocated resources (e.g., `packBuf` alloc at `:59`, then `CreateTensorWithDataAsOrtValue` fails at `:161-162` leaving the earlier buffers/modules allocated).
- `poc/d3d12_cuda/probe_rife.h:176-198` — `cleanupRife` (only reached on the success path; skipped when `ortTimedOut`).
- `poc/d3d12_cuda/nvdec_present_probe.cpp:141` — `Presenter::init` likewise returns false at many points without full cleanup.

## Why
- On partial init failure, already-allocated buffers/modules are not all released. Bounded: the probe exits on init failure and the OS reclaims device memory.

## Fix direction (only if ever needed)
- None required (the process exits on init failure); free prior resources on each failure return only if init-failure leaks ever become material.
