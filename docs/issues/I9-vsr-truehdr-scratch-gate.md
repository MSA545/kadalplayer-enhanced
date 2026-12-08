# I9 — VSR/TrueHDR disabled when SDK reports scratch buffer needed

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/rtx_ngx_wrapper.h:138-141` — VSR gate: `GetScratchBufferSize(VSR) == 1 && byteSize == 0` (otherwise VSR disabled).
- `poc/d3d12_cuda/rtx_ngx_wrapper.h:151-154` — TrueHDR gate, same shape.
- Readback check sites: `poc/d3d12_cuda/nvdec_present_probe.cpp:456` (base), `:469` (VSR), `:490` (TrueHDR).

## Why
- Official NVIDIA samples allocate the scratch buffer when `GetScratchBufferSize > 0`; this gate disables the feature instead. Conservative design — REFUTED as the root cause of gogon's "VSR/HDR not working" report: gogon `app.log` shows `RTX VSR evaluate count=647` (= `presentFrameTotal`) and `firstFrameRGBADiagnosticReadback count=21` (= 7×3, the base + VSR + TrueHDR readback sites at `:456` / `:469` / `:490`), i.e. both features passed init/scratch and readback on the 4070 Ti Super. No evidence it trips on any system; revisit only with a log showing `Get=1, VSR.Available=1` plus a disable message.

## Fix direction (only if ever needed)
- Allocate the scratch buffer instead of disabling — only if a system actually reports `byteSize > 0`.
