"""Benchmark runner: RIFE throughput matrix on the 720p30 sample.

Usage:  python run_bench.py [--repeat N]

Prints one line per configuration:
  backend streams graph nhwc tf32 model | fps | wall_s | rc
"""

import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
VS_ROOT = TOOLS / "vs" / "vapoursynth"
VSPIPE = VS_ROOT / "VSPipe.exe"
SCRIPT = TOOLS / "bench_720p30.vpy"

BENCH_VPY = """\
import os
import vapoursynth as vs
from vapoursynth import core
import vsmlrt

backend_name = os.environ.get("BENCH_BACKEND", "ort")
streams = int(os.environ.get("BENCH_STREAMS", "1"))
fp16 = bool(int(os.environ.get("BENCH_FP16", "1")))
graph = bool(int(os.environ.get("BENCH_GRAPH", "0")))
nhwc = bool(int(os.environ.get("BENCH_NHWC", "0")))
model = int(os.environ.get("BENCH_MODEL", "425"))

clip = core.std.BlankClip(width=1280, height=720, format=vs.RGBH, length=150, fpsnum=30, fpsden=1)
if backend_name == "trt":
    backend = vsmlrt.Backend.TRT(device_id=0, fp16=fp16, num_streams=streams, use_cuda_graph=graph)
else:
    backend = vsmlrt.Backend.ORT_CUDA(device_id=0, fp16=fp16, num_streams=streams,
                                      use_cuda_graph=graph, prefer_nhwc=nhwc)
out = vsmlrt.RIFE(clip, multi=2, model=model, backend=backend, _implementation=2)
out.set_output()
"""

MODELS = {
    "v4.25": 425,
    "v4.18": 418,
    "v4.25_lite": 4251,
    "v4.26": 426,
    "v4.9": 49,
}


def _ensure_script(path: Path) -> Path:
    if not path.is_file():
        path.write_text(BENCH_VPY, encoding="utf-8")
    return path


def run_one(script: Path = SCRIPT, **env):
    e = dict(os.environ)
    e["PYTHONHOME"] = str(VS_ROOT)
    e["PYTHONPATH"] = str(VS_ROOT / "VapourSynthScripts")
    e["PATH"] = str(VS_ROOT) + os.pathsep + e.get("PATH", "")
    for k, v in env.items():
        e[k] = str(v)
    t0 = time.time()
    try:
        r = subprocess.run(
            [str(VSPIPE), str(script), ".", "--filter-time"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", errors="replace",
            env=e, timeout=180,
        )
        out = r.stdout or ""
    except subprocess.TimeoutExpired:
        return None, 180.0, "TIMEOUT"
    wall = time.time() - t0
    m = re.search(r"Output\s+\d+\s+frames?\s+in\s+([\d.]+)\s+seconds?\s+\(([\d.]+)\s+fps\)", out)
    if not m:
        # fallback: count model filter seconds
        m2 = re.search(r"ort\.Model\s+parallel\s+[\d.]+\s+([\d.]+)", out)
        return None, wall, ("parse-fail rc=%d" % r.returncode)
    frames = 300
    secs, fps = float(m.group(1)), float(m.group(2))
    return fps, wall, "rc=%d" % (r.returncode & 0xFFFFFFFF)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repeat", type=int, default=1, help="repeat each config")
    ap.add_argument("--configs", default=None,
                    help="comma list of names; default = all")
    ap.add_argument("--script", type=str, default=None,
                    help="custom .vpy script (default: auto-generated tools/bench_720p30.vpy)")
    args = ap.parse_args()
    script = _ensure_script(Path(args.script) if args.script else SCRIPT)
    configs = [
        # (label, dict)
        ("ort v4.25 fp16 s1", {"BENCH_BACKEND": "ort", "BENCH_STREAMS": 1}),
        ("ort v4.25 fp16 s4", {"BENCH_BACKEND": "ort", "BENCH_STREAMS": 4}),
        ("ort v4.25 fp16 s4 nhwc", {"BENCH_BACKEND": "ort", "BENCH_STREAMS": 4, "BENCH_NHWC": 1}),
        ("ort v4.25 fp16 s4 graph", {"BENCH_BACKEND": "ort", "BENCH_STREAMS": 4, "BENCH_GRAPH": 1}),
        ("ort v4.25 fp32 s4", {"BENCH_BACKEND": "ort", "BENCH_FP16": 0, "BENCH_STREAMS": 4}),
        ("ort v4.25_lite fp16 s4", {"BENCH_MODEL": 4251, "BENCH_STREAMS": 4}),
        ("ort v4.26 fp16 s4", {"BENCH_MODEL": 426, "BENCH_STREAMS": 4}),
        ("trt v4.25 fp16 s1", {"BENCH_BACKEND": "trt", "BENCH_STREAMS": 1}),
        ("trt v4.25 fp16 s2", {"BENCH_BACKEND": "trt", "BENCH_STREAMS": 2}),
        ("trt v4.25 fp16 s1 graph", {"BENCH_BACKEND": "trt", "BENCH_STREAMS": 1, "BENCH_GRAPH": 1}),
    ]
    if args.configs:
        wanted = set(args.configs.split(","))
        configs = [c for c in configs if c[0] in wanted]

    for label, env in configs:
        best = None
        for _ in range(max(1, args.repeat)):
            fps, wall, rc = run_one(script=script, **env)
            if fps is not None:
                best = max(best or 0, fps)
        if best is None:
            print("{:<32} | FAILED | wall={:.1f}s | {}".format(label, wall, rc))
        else:
            print("{:<32} | {:>6.2f} fps | wall={:.1f}s | {}".format(label, best, wall, rc))


if __name__ == "__main__":
    main()
