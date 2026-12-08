# I8 — NGX parameter vtable layout hardcoded

Status: open — info (no action unless evidence). Source: v0.7.x audit (`rotating_plans.md`); citations re-verified 2026-12-08 against the 0.7.x source tree.

## Where
- `poc/d3d12_cuda/rtx_ngx_wrapper.h:12-16` — ABI note: parameter Set/Get is driven through an explicit MSVC-layout vtable (zig x64 / Itanium cannot call the overloaded MSVC virtual interface directly).
- `poc/d3d12_cuda/rtx_ngx_wrapper.h:330-331` — `paramsVtable` casts the SDK parameter object via `reinterpret_cast<Params::VTable*>`.

## Why
- The wrapper casts the SDK parameter object through an explicit MSVC vtable layout instead of the SDK header. Pinned to the current SDK version; breaks if NVIDIA reorders the vtable. Documented tradeoff (avoids the SDK header dependency).

## Fix direction (only if ever needed)
- None required; re-verify the vtable layout on NVIDIA RTX Video SDK upgrades.
