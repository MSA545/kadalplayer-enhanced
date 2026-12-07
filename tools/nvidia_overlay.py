#!/usr/bin/env python3
"""Elevated helper: toggle the NVIDIA overlay suppression for KadalPlayer's playback exes.

Usage:
    python tools/nvidia_overlay.py --off [--out result.json]
    python tools/nvidia_overlay.py --on  [--out result.json]
    python tools/nvidia_overlay.py --status [--out result.json]

--off     Write the KadalPlayer DRS profile disabling the NVIDIA App /
          GeForce overlay for every shipped playback exe. Needs an elevated process.
--on      Remove the suppression (restore the driver default). Elevated too.
--status  Read-only state report: "disabled" or "default".

With --out, a JSON file {"ok": bool, "state": str, "message": str} is written
instead of printing. The GUI launches this script via
    shell32.ShellExecuteW(None, "runas", ...) with the script path
and then reads the result file. Run directly for manual use / testing.
"""

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from kadal_player import nvidia  # noqa: E402


def _is_admin():
    try:
        import ctypes
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("--off", action="store_true",
                       help="disable the NVIDIA overlay for KadalPlayer's exes")
    group.add_argument("--on", action="store_true",
                       help="re-enable the NVIDIA overlay")
    group.add_argument("--status", action="store_true",
                       help="report the current overlay state")
    ap.add_argument("--out", metavar="result.json",
                    help="write a JSON result file instead of printing")
    args = ap.parse_args(argv)

    result = {"ok": False, "state": "unknown", "message": ""}
    try:
        if args.status:
            state = nvidia.overlay_state()
            result.update({"ok": True, "state": state,
                           "message": "overlay state for KadalPlayer: {}".format(state)})
        else:
            if not _is_admin():
                raise nvidia.NvapiError(
                    "this operation needs an elevated process (one UAC "
                    "prompt); run the toggle from the Kadal Player GUI")
            want_disabled = args.off
            state = nvidia.set_overlay_state(enabled=not want_disabled)
            result.update({
                "ok": True,
                "state": state,
                "message": ("NVIDIA overlay disabled for KadalPlayer." if state == "disabled"
                            else "NVIDIA overlay re-enabled for KadalPlayer (driver default)."),
            })
    except Exception as exc:
        result.update({"ok": False, "message": str(exc)})

    if args.out:
        Path(args.out).write_text(json.dumps(result, indent=2),
                                  encoding="utf-8")
    else:
        print(json.dumps(result, indent=2))
        if not result["ok"]:
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
