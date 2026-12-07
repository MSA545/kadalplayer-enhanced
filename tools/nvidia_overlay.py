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

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from kadal_player import nvidia  # noqa: E402


def main(argv=None):
    return nvidia.overlay_cli(argv)


if __name__ == "__main__":
    sys.exit(main())
