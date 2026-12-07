"""Kadal Player (no console)."""

import sys
import logging
from logging.handlers import RotatingFileHandler
from pathlib import Path

if getattr(sys, "frozen", False):
    PLAYER_DIR = Path(sys.executable).resolve().parent
else:
    PLAYER_DIR = Path(__file__).resolve().parent
    sys.path.insert(0, str(PLAYER_DIR))

if len(sys.argv) >= 2 and sys.argv[1] == "--nvidia-overlay":
    from kadal_player import nvidia
    sys.exit(nvidia.overlay_cli(sys.argv[2:]))

# Capture import and Tk startup failures too; a .pyw launcher has no console
# to show an uncaught traceback.
LOG_DIR = PLAYER_DIR / "logs"
LOG_DIR.mkdir(parents=True, exist_ok=True)
app_handler = RotatingFileHandler(
    LOG_DIR / "app.log", maxBytes=5 * 1024 * 1024,
    backupCount=3, encoding="utf-8")
error_handler = RotatingFileHandler(
    LOG_DIR / "error.log", maxBytes=5 * 1024 * 1024,
    backupCount=3, encoding="utf-8")
error_handler.setLevel(logging.ERROR)
logging.basicConfig(
    level=logging.DEBUG,
    format="%(asctime)s - %(levelname)s - %(message)s",
    datefmt="%Y-%m-%d %H:%M:%S",
    handlers=[app_handler, error_handler],
)

try:
    logging.getLogger(__name__).info(
        "Launcher started with %s", sys.executable)
    from kadal_player.gui import App  # noqa: E402

    if __name__ == "__main__":
        app = App()
        app.mainloop()
except Exception:
    logging.getLogger(__name__).exception("Application startup or main loop failed")
    raise
