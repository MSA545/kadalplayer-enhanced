import os
import re
import sys
from pathlib import Path

if getattr(sys, "frozen", False):
    PLAYER_DIR = Path(sys.executable).resolve().parent
else:
    PLAYER_DIR = Path(__file__).resolve().parent.parent
TOOLS_DIR = PLAYER_DIR / "tools"


def tools_dir() -> Path:
    TOOLS_DIR.mkdir(parents=True, exist_ok=True)
    return TOOLS_DIR


def download_dir() -> Path:
    return TOOLS_DIR / "downloads"


def mpv_dir() -> Path:
    return TOOLS_DIR / "mpv"


def mpv_exe() -> Path:
    return mpv_dir() / "mpv.exe"


def mpv_config_dir() -> Path:
    return mpv_dir() / "portable_config"


def shaders_dir() -> Path:
    return mpv_config_dir() / "shaders"


def vs_root() -> Path:
    return TOOLS_DIR / "vs"


def seven_zr() -> Path:
    return TOOLS_DIR / "7zr.exe"


def find_vs_root() -> Path | None:
    """Locate the extracted VapourSynth portable root (contains VSScript.dll)."""
    base = vs_root()
    candidates = [base]
    if base.exists():
        candidates += sorted([p for p in base.iterdir() if p.is_dir()])
    for c in candidates:
        if (c / "VSScript.dll").exists() and (c / "VapourSynth.dll").exists():
            return c
    return None


def find_vsmlrt_py(vs: Path) -> Path | None:
    """Locate the vsmlrt.py wrapper inside the VS portable package."""
    if not vs.exists():
        return None
    for p in vs.rglob("vsmlrt.py"):
        return p
    return None


def find_rife_model(vs: Path) -> Path | None:
    """Find any RIFE onnx model shipped in the package."""
    if not vs.exists():
        return None
    for p in vs.rglob("rife_v*.onnx"):
        return p
    return None


EXTRACTING_MARKER = ".extracting"
RIFE_EXTRACTING_MARKER = ".extracting_rife"


def is_extracting() -> bool:
    """True when a previous extraction was interrupted (marker left behind)."""
    return ((mpv_dir() / EXTRACTING_MARKER).exists()
            or (vs_root() / EXTRACTING_MARKER).exists()
            or (vs_root() / RIFE_EXTRACTING_MARKER).exists())


def is_installed() -> bool:
    if is_extracting():
        return False
    if not mpv_exe().exists():
        return False
    vs = find_vs_root()
    return vs is not None and find_vsmlrt_py(vs) is not None and find_rife_model(vs) is not None


def vs_env(vs: Path | None = None) -> dict:
    """Environment for mpv so VapourSynth + its python resolve correctly."""
    env = dict(os.environ)
    root = vs or find_vs_root()
    if root:
        env["PATH"] = str(root) + os.pathsep + env.get("PATH", "")
        if not env.get("PYTHONHOME"):
            env["PYTHONHOME"] = str(root)
    return env

def native_probe() -> Path:
    return PLAYER_DIR / "poc" / "d3d12_cuda" / "nvdec_present_probe.exe"

def native_probe_dir() -> Path:
    return PLAYER_DIR / "poc" / "d3d12_cuda"

def _ver_key(p: Path):
    return [int(x) for x in re.findall(r"\d+", p.name)]

def native_ffmpeg_bin() -> Path:
    base = PLAYER_DIR / "poc" / "toolchain" / "ffmpeg"
    match = next(iter(sorted(base.glob("ffmpeg-*"), key=_ver_key, reverse=True)), None)
    return (match or base) / "bin"

def is_native_available() -> bool:
    return native_probe().exists() and native_ffmpeg_bin().is_dir()
