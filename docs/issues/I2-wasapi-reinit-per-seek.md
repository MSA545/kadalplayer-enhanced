# I2 — WASAPI audio re-initialized per seek

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/nvdec_present_probe.cpp:615` — `audioSetup` at mapping-thread start.
- `poc/d3d12_cuda/nvdec_present_probe.cpp:764` — `teardownAudio` at mapping-thread exit.
- `poc/d3d12_cuda/probe_audio.h:42-56` — `teardownAudio` releases the WASAPI client/clock and clears `hasClockAnchor` / `baseAudioPts` / `baseClockPos` at `:54`.
- `poc/d3d12_cuda/nvdec_present_probe.cpp:970-971` — `doSeek` joins the mapping thread; `onSequence` (`:784`) spawns a new one.

## Why
- Every seek tears WASAPI down and re-initializes it (fresh audio clock and anchor), so audio briefly stops/starts around the seek point. Bounded, expected behavior; live seek tests passed (user-verified fwd/bwd).
- Correction 2026-12-07 (advisory): the earlier "anchor never cleared" claim was WRONG — `teardownAudio` clears it (`probe_audio.h:54`); the real mechanism is per-seek WASAPI re-init.

## Fix direction (only if ever needed)
- None required; revisit only if post-seek audio glitches or drift are reported.
