# I6 — HDR10 metadata simplified: content light levels = mastering luminance

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/nvdec_present_probe.cpp:206-209` — `MaxMasteringLuminance`, `MaxContentLightLevel`, and `MaxFrameAverageLightLevel` are all set to `rtxHdrMaxLuminance`.

## Why
- In real HDR10 metadata these differ (content light level is per-content). Approximate metadata can make display tone-mapping slightly suboptimal. Not a crash.

## Fix direction (only if ever needed)
- None required; populate true per-content light levels only if a display mis-tonemaps.
