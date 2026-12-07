"""Real-time GPU video player: frame interpolation (RIFE via VapourSynth)
plus GPU upscaling (Anime4K shaders) on top of mpv."""

from . import paths
from . import setup
from . import pipeline

__all__ = ["paths", "setup", "pipeline"]
