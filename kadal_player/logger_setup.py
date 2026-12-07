import logging
from logging.handlers import RotatingFileHandler
import queue
from pathlib import Path

class TkinterHandler(logging.Handler):
    """A logging handler that sends log records to a Tkinter queue."""
    def __init__(self, log_queue: queue.Queue):
        super().__init__()
        self.log_queue = log_queue

    def emit(self, record):
        msg = self.format(record)
        # We pass the kind of message so the GUI knows how to route it
        if record.levelno >= logging.ERROR:
            self.log_queue.put(("log", f"ERROR: {msg}"))
        elif record.levelno >= logging.WARNING:
            self.log_queue.put(("log", f"WARNING: {msg}"))
        else:
            self.log_queue.put(("log", msg))

def setup_logging(log_dir: Path, log_queue: queue.Queue):
    """Initializes the logging system: rotating file handlers and Tkinter bridge."""
    log_dir.mkdir(parents=True, exist_ok=True)
    app_log = log_dir / "app.log"
    error_log = log_dir / "error.log"
    
    logger = logging.getLogger()
    logger.setLevel(logging.DEBUG)
    
    # Close and clear existing handlers
    for h in list(logger.handlers):
        logger.removeHandler(h)
        h.close()
    
    # Common formatter
    formatter = logging.Formatter('%(asctime)s - %(levelname)s - %(message)s', datefmt='%Y-%m-%d %H:%M:%S')

    # 1. App File Handler (DEBUG+)
    app_handler = RotatingFileHandler(app_log, maxBytes=5*1024*1024, backupCount=3, encoding='utf-8')
    app_handler.setLevel(logging.DEBUG)
    app_handler.setFormatter(formatter)
    logger.addHandler(app_handler)

    # 2. Error File Handler (ERROR+)
    error_handler = RotatingFileHandler(error_log, maxBytes=5*1024*1024, backupCount=3, encoding='utf-8')
    error_handler.setLevel(logging.ERROR)
    error_handler.setFormatter(formatter)
    logger.addHandler(error_handler)

    # 3. Tkinter Handler (UI bridge)
    tk_handler = TkinterHandler(log_queue)
    tk_handler.setLevel(logging.INFO)
    tk_formatter = logging.Formatter('%(message)s')
    tk_handler.setFormatter(tk_formatter)
    logger.addHandler(tk_handler)
    
    return logger

