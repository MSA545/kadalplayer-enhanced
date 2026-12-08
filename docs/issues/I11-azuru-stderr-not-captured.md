# I11 — azuru error.log empty: probe stderr not captured

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); paths re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `beta test logs/azuru/error.log` and `beta test logs/azuru/drive-download-20261206T033221Z-1-001/error.log` (both 0 bytes).
- Note: these are local tester-log paths (the project's `beta test logs/` folder), NOT tracked in this repository.

## Why
- That tester's run produced no probe stderr, so any native-backend issue is undiagnosable from the shipped logs (only launcher INFO lines in `app.log`). An observability gap in the tester handout / setup, not a code defect per se.
- Related: I12 — the architecture persists probe stderr only on failure.

## Fix direction (only if ever needed)
- None required; see I12 for the broader stderr-persistence gap.
