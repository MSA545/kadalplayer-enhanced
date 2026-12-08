# I4 — RIFE RunAsync busy-wait capped at 3s

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/probe_rife.h:243-244` — busy-wait `for (i < 3000 && !done) sleep 1ms`; on expiry sets `ortTimedOut` and returns false.

## Why
- The 3s cap is generous on normal GPUs; on a contended GPU a slow first inference can exceed it → spurious `ortTimedOut` → session torn down. UAF-guarded: `cleanupRife` (`:176-198`) skips the ORT releases when `ortTimedOut` (`:178`), so the in-flight RunAsync is not freed underneath it (no hang / UAF). No action unless timeouts appear in logs.

## Fix direction (only if ever needed)
- None required; raise the cap only if `RunAsync did not complete within timeout` shows up on target GPUs.
