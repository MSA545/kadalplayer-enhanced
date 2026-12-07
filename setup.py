"""One-time setup for the Kadal Player beta build.

Downloads the mpv + VapourSynth + RIFE + Anime4K dependency stack (same
deps as the player's in-app Setup / Update button), installs the bundled
ORT 1.32.0 DLLs (the VapourSynth portable ships ORT 1.23.0, which the native
probe's ORT API version cannot use), then verifies that the native D3D12 probe
is in place and its runtime deps resolve. Safe to re-run: components already
present are skipped.

Usage:  python setup.py
Exits non-zero when any mandatory check fails; optional items are reported.
"""

import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from kadal_player import paths
from kadal_player.setup import ensure_all, ORT_DLLS

def verify_native_probe(report=print):
    """Check that the native probe and its runtime deps are present.

    Returns a list of (name, ok, note). RTX SDK and PTX checks: report only;
    callers decide what is required."""
    items = []

    def check(name, ok, note=""):
        items.append((name, ok, note))
        return ok

    probe = paths.native_probe()
    check("Native probe binary", probe.exists(), str(probe))

    probe_dir = paths.native_probe_dir()
    for ptx in ("nv12_rgba8.ptx", "p016_to_rgba10.ptx",
                "nv12_rgb.ptx", "p016_to_rgb_float.ptx"):
        check("Probe PTX {}".format(ptx), (probe_dir / ptx).exists())

    ffmpeg_bin = paths.native_ffmpeg_bin()
    check("Bundled FFmpeg DLLs",
          ffmpeg_bin.is_dir() and (ffmpeg_bin / "avformat-63.dll").exists(),
          str(ffmpeg_bin))

    vsr = probe_dir / "nvngx_vsr.dll"
    truehdr = probe_dir / "nvngx_truehdr.dll"
    check("RTX Video SDK VSR (optional)", vsr.exists(), str(vsr))
    check("RTX Video SDK TrueHDR (optional)", truehdr.exists(), str(truehdr))

    vs = paths.vs_root()
    vsort = vs / "vapoursynth" / "vapoursynth64" / "plugins" / "vsort"
    vsmlrt = vs / "vapoursynth" / "vapoursynth64" / "plugins" / "vsmlrt-cuda"

    check("RIFE model (onnx)", paths.find_rife_model(vs) is not None,
          str(vs / "vapoursynth" / "vapoursynth64" / "plugins" / "models" / "rife_v2"))
    for name in ORT_DLLS:
        check("ORT {}".format(name), (vsort / name).exists(), str(vsort / name))
    check("cudnn64_9.dll", (vsmlrt / "cudnn64_9.dll").exists(),
          str(vsmlrt / "cudnn64_9.dll"))

    for name, ok, note in items:
        report("  [{}] {}{}".format(
            "PASS" if ok else "FAIL", name, " - " + note if note and not ok else ""))
    return items


def main():
    t0 = time.time()
    print("Kadal Player beta build - setup")
    print("=" * 60)

    print("Step 1: download dependency stack + install bundled ORT 1.32.0 DLLs (probe needs GetApi(32))")
    state = {"label": None, "last_print": -float("inf")}

    def progress(label, have, total):
        if label != state["label"]:
            state["label"] = label
            state["last_print"] = -float("inf")
        if not total:
            print("  {}".format(label))
            return
        pct = have / total
        if pct - state["last_print"] < 0.05 and pct < 1.0:
            return
        state["last_print"] = pct
        print("  {} [{:.0%}]".format(label, pct))

    try:
        ensure_all(progress=progress, report=print)
    except Exception as exc:
        print("Setup FAILED: {}".format(exc))
        return 1

    print("-" * 60)
    print("Step 2: verify native D3D12 probe")
    items = verify_native_probe()
    required = {"Native probe binary", "Bundled FFmpeg DLLs",
                "RIFE model (onnx)", "cudnn64_9.dll"}
    required |= {"ORT {}".format(n) for n in ORT_DLLS}
    required |= {"Probe PTX {}".format(n) for n in ("nv12_rgba8.ptx",
                                                  "p016_to_rgba10.ptx",
                                                  "nv12_rgb.ptx",
                                                  "p016_to_rgb_float.ptx")}
    failed_required = [n for n, ok2, _ in items
                       if not ok2 and n in required]
    if failed_required:
        print("-" * 60)
        print("Setup FAILED: missing required native probe component(s): "
              + ", ".join(failed_required))
        return 1

    elapsed = time.time() - t0
    print("-" * 60)
    print("Setup complete in {:.1f}s.".format(elapsed))
    print("Native probe ready (VSR/TrueHDR optional; missing DLLs degrade gracefully).")
    print("Run the player with:  python kadal.py   (or double-click KadalPlayer.pyw)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
