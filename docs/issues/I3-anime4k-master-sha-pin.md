# I3 — Anime4K shaders tracked on master + SHA-256 pinned

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `kadal_player/setup.py:41` — `SHADER_BASE = "https://raw.githubusercontent.com/bloc97/Anime4K/master/glsl/"` (tracks the moving `master` branch).
- `kadal_player/setup.py:37-40` — shader list (2 shaders after the v0.7.x trim); hashes pinned in `EXPECTED_SHA256` at `:52-53`.
- Release URLs are immutable tags: MPV_URL `:30-31`, VS_BASE / VS_001 / VS_002 `:32-35`, MODEL_URL `:43-44`.

## Why
- Release URLs are immutable tags, but the shaders track the moving `master` branch while downloads are hash-pinned → any upstream shader edit breaks setup with a hash mismatch until the pin at `:52-53` is bumped. Maintenance fragility by design (reproducibility tradeoff).

## Fix direction (only if ever needed)
- None required; bump the shader hashes when upstream edits them. Optionally pin shaders to a commit/tag instead of `master`.
