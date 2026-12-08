# I12 — probe stderr not persisted on clean runs

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `kadal_player/gui.py:434` — `log = lambda m: post("log", m)` inside `_worker` (probe log lines posted to the GUI queue only).
- `kadal_player/gui.py:450-455` — `tail = deque(maxlen=30)`; `_native_log` appends to the tail and posts to the widget.
- `kadal_player/gui.py:471-473` — rc=18 clean-stop path logs to the widget only.
- `kadal_player/gui.py:480-485` — the ONLY file persistence of probe stderr: the failure tail `"\n".join(tail)` embedded in an ERROR record (`:481-484`).
- `kadal_player/logger_setup.py:40-56` — file handlers (`app.log` / `error.log`) receive only `logging` records.
- `kadal_player/gui.py:577` — `_append_log` is widget-only (2000-line cap, in-memory); never reaches a file.

## Why
- Every probe stderr line goes to the GUI log widget only. Files (`app.log` / `error.log`) receive probe stderr exclusively via the failure tail (deque maxlen=30 embedded in the ERROR record). On a clean run (rc=18, user closes the window) ZERO probe stderr is persisted — timing dumps and startup lines (live vs offscreen HDR, VSR target dims) live only in the in-memory widget and are lost on close.
- Consequence: shipped logs from clean runs contain no native-backend diagnostics, and the live-HDR open question cannot be answered from files on any build generation. Verified 2026-12-08 against the 0.7.x tree; gogon's timing tail survived only because that run failed (rc=16).
- Relation: same family as I11 but broader — I11 = a tester run produced no stderr at all; this = the architecture persists probe stderr only on failure.
- Severity: Info — observability gap only; no functional impact on playback.

## Fix direction (only if ever needed)
- Mirror each `_native_log` line into `logging.getLogger(__name__).info(...)`, or persist the tail on clean exit too.
- Verification that works today without code change: run `nvdec_present_probe.exe` directly from a console with stderr captured — the probe is a console app, so startup lines are visible.
