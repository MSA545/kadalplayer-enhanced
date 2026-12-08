# I1 — mpv exit 0xC0000409 mapped to "Ready."

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `kadal_player/gui.py:532-536` — the `elif (rc & 0xFFFFFFFF) == 0xC0000409:` branch on the mpv hard-terminate path logs the fail-fast and posts status `"Ready."` (`:536`).

## Why
- Intentional: teardown fail-fast (stack-cookie / `STATUS_FAIL_FAST_EXCEPTION`) is expected on the hard-terminate path — the comment documents it. But the same NTSTATUS can also indicate a genuine crash (real stack corruption), which would be silently presented as normal. No action unless crashes get misattributed.

## Fix direction (only if ever needed)
- None required. If a real crash is ever misattributed, distinguish the fail-fast flag from other exception codes before mapping to `"Ready."`.
