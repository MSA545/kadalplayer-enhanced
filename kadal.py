"""Kadal Player entry point (console)."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))


def main():
    from kadal_player.gui import App
    app = App()
    app.mainloop()


if __name__ == "__main__":
    main()
