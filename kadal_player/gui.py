import os
import queue
import sys
import threading
from collections import deque
import tkinter as tk
from pathlib import Path
from tkinter import ttk, filedialog, scrolledtext, messagebox

from . import paths
from . import pipeline
from . import setup as setup_mod
from . import hdr_detect
from . import nvidia
from .logger_setup import setup_logging
import logging

VIDEO_EXTS = {".mp4", ".mkv", ".mov", ".avi", ".webm", ".ts", ".m4v",
              ".flv", ".wmv", ".mpg", ".mpeg", ".m2ts", ".vob", ".3gp"}


class App(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("Kadal Player - RIFE frame gen + GPU upscale")
        self.geometry("820x620")
        self.minsize(680, 520)
        
        self._queue = queue.Queue()
        self._running = False
        self._stop = None
        self._workerDone = threading.Event()
        self._files = []
        
        # Initialize Logging
        log_dir = paths.PLAYER_DIR / "logs"
        self.logger = setup_logging(log_dir, self._queue)

        try:
            ttk.Style(self).theme_use("vista")
        except tk.TclError:
            pass
        
        self._build_ui()
        self._apply_hdr_state()
        self._refresh()
        self.report_callback_exception = self._report_callback_exception
        self._ensure_overlay_disabled()
        try:
            from .dnd import DragDropFiles
            self._dnd = DragDropFiles(self, self._on_dropped)
        except Exception:
            self._dnd = None
        self.bind("<FocusIn>", self._on_focus_in)
        self.after(120, self._poll)
        self.protocol("WM_DELETE_WINDOW", self._on_close)
    def _report_callback_exception(self, exc_type, exc_value, traceback):
        logging.getLogger(__name__).error(
            "Unhandled Tk callback exception", exc_info=(exc_type, exc_value, traceback))
        self._append_log("ERROR: unhandled UI callback: {}".format(exc_value))


    # ------------------------------------------------------------------ UI - #

    def _build_ui(self):
        pad = {"padx": 8, "pady": 4}
        frm = ttk.Frame(self, padding=10)
        frm.pack(fill="both", expand=True)
        frm.columnconfigure(1, weight=1)

        ttk.Label(frm, text="Folder:").grid(row=0, column=0, sticky="w", **pad)
        self.folder_var = tk.StringVar()
        ttk.Entry(frm, textvariable=self.folder_var).grid(row=0, column=1, sticky="ew", **pad)
        ttk.Button(frm, text="Browse...", command=self._pick_folder).grid(row=0, column=2, **pad)

        listrow = ttk.Frame(frm)
        listrow.grid(row=1, column=0, columnspan=3, sticky="nsew", **pad)
        listrow.columnconfigure(0, weight=1)
        listrow.rowconfigure(0, weight=1)
        frm.rowconfigure(1, weight=1)
        self.listbox = tk.Listbox(listrow, font=("Segoe UI", 10), activestyle="dotbox")
        self.listbox.grid(row=0, column=0, sticky="nsew")
        sb = ttk.Scrollbar(listrow, command=self.listbox.yview)
        sb.grid(row=0, column=1, sticky="ns")
        self.listbox.config(yscrollcommand=sb.set)
        self.listbox.bind("<Double-Button-1>", lambda e: self._play())
        self.listbox.bind("<Return>", lambda e: self._play())

        opts = ttk.LabelFrame(frm, text="Real-time effects", padding=8)
        opts.grid(row=2, column=0, columnspan=3, sticky="ew", **pad)

        self.frame_gen_var = tk.BooleanVar(value=True)
        self.frame_gen_cb = ttk.Checkbutton(opts,
                                text="Frame generation (RIFE, AI on GPU)",
                                variable=self.frame_gen_var)
        self.frame_gen_cb.grid(row=0, column=0, sticky="w", **pad)

        self.upscale_var = tk.BooleanVar(value=True)
        self.upscale_cb = ttk.Checkbutton(opts, text="Upscale",
                        variable=self.upscale_var)
        self.upscale_cb.grid(row=0, column=1, sticky="w", **pad)

        ttk.Label(opts, text="Output target:").grid(row=0, column=2, sticky="w", **pad)
        self.upscale_target_var = tk.StringVar(value="1440p")
        self.upscale_target_box = ttk.Combobox(opts, textvariable=self.upscale_target_var,
                     state="readonly", width=9, values=("1080p", "1440p"))
        self.upscale_target_box.grid(row=0, column=3, sticky="w", **pad)

        ttk.Label(opts, text="RIFE model:").grid(row=1, column=0, sticky="w", **pad)
        self.mode_var = tk.StringVar(value="quality")
        self.mode_box = ttk.Combobox(opts, textvariable=self.mode_var,
                     state="readonly", width=14, values=("quality", "speed"))
        self.mode_box.grid(row=1, column=1, sticky="w", **pad)

        mult_row = ttk.Frame(opts)
        mult_row.grid(row=1, column=2, sticky="w", **pad)
        ttk.Label(mult_row, text="Multiplier:").pack(side="left")
        self.mult_var = tk.StringVar(value="4x")
        self.mult_box = ttk.Combobox(mult_row, textvariable=self.mult_var,
                                     state="readonly", width=5,
                                     values=("2x", "4x", "6x"))
        self.mult_box.pack(side="left", padx=(4, 0))

        ttk.Label(opts, text="Upscale method:").grid(row=2, column=0, sticky="w", **pad)
        self.method_var = tk.StringVar(value="anime4k")
        self.method_box = ttk.Combobox(opts, textvariable=self.method_var,
                     state="readonly", width=18, values=("anime4k", "ai"))
        self.method_box.grid(row=2, column=1, sticky="w", **pad)

        self.stats_var = tk.BooleanVar(value=False)
        self.stats_cb = ttk.Checkbutton(opts, text="OSD stats (press i in mpv)",
                        variable=self.stats_var)
        self.stats_cb.grid(row=2, column=2, sticky="w", **pad)

        ttk.Label(opts, text="Render API:").grid(row=3, column=0, sticky="w", **pad)
        self.gpu_var = tk.StringVar(value="DirectX 11")
        self.gpu_box = ttk.Combobox(opts, textvariable=self.gpu_var,
                     state="readonly", width=14, values=("Vulkan", "DirectX 11"))
        self.gpu_box.grid(row=3, column=1, sticky="w", **pad)

        self.vsync_var = tk.BooleanVar(value=False)
        self.vsync_cb = ttk.Checkbutton(opts,
                        text="Disable vsync (present immediately, may tear)",
                        variable=self.vsync_var)
        self.vsync_cb.grid(row=4, column=0, columnspan=3, sticky="w", **pad)

        bk_row = ttk.Frame(opts)
        bk_row.grid(row=5, column=0, columnspan=3, sticky="ew", **pad)
        ttk.Label(bk_row, text="Backend:").pack(side="left")
        self.backend_var = tk.StringVar(value="mpv (existing)")
        self.backend_box = ttk.Combobox(bk_row, textvariable=self.backend_var,
                                        state="readonly", width=26,
                                        values=("mpv (existing)", "Native (D3D12)"))
        self.backend_box.pack(side="left", padx=(6, 0))
        self.fallback_var = tk.BooleanVar(value=False)
        self.fallback_cb = ttk.Checkbutton(bk_row,
                                            text="If native fails, fall back to mpv",
                                            variable=self.fallback_var)
        self.fallback_cb.pack(side="left", padx=(12, 0))

        self.target_var = tk.StringVar(value="")
        ttk.Label(opts, textvariable=self.target_var, foreground="#666666") \
            .grid(row=6, column=0, columnspan=3, sticky="w", **pad)

        self.hdr_var = tk.BooleanVar(value=False)
        self.hdr_cb = ttk.Checkbutton(opts, text="HDR (HDR10 / advanced color display)",
                                      variable=self.hdr_var)
        self.hdr_cb.grid(row=7, column=0, sticky="w", **pad)
        self.hdr_status_var = tk.StringVar(value="HDR detection pending")
        ttk.Label(opts, textvariable=self.hdr_status_var, foreground="#888888") \
            .grid(row=7, column=1, columnspan=2, sticky="w", **pad)
        self.mult_var.trace_add("write", lambda *_: self._update_target())
        self.upscale_target_var.trace_add("write", lambda *_: self._update_target())
        self.backend_var.trace_add("write", lambda *_: (self._apply_backend_state(), self._apply_hdr_state(), self._update_target()))
        self.upscale_var.trace_add("write", lambda *_: (self._apply_backend_state(), self._update_target()))
        self.frame_gen_var.trace_add("write", lambda *_: self._update_target())
        self._update_target()
        self._apply_backend_state()

        self.status_var = tk.StringVar(value="Ready.")
        ttk.Label(frm, textvariable=self.status_var, foreground="#333333") \
            .grid(row=3, column=0, columnspan=3, sticky="w", **pad)

        self.progress = ttk.Progressbar(frm, maximum=100.0, value=0.0)
        self.progress.grid(row=4, column=0, columnspan=3, sticky="ew", **pad)

        btns = ttk.Frame(frm)
        btns.grid(row=5, column=0, columnspan=3, sticky="e", **pad)
        self.setup_btn = ttk.Button(btns, text="Setup / Update", command=self._setup)
        self.setup_btn.pack(side="left", padx=4)
        self.play_btn = ttk.Button(btns, text="Play", command=self._play)
        self.play_btn.pack(side="left", padx=4)
        self.stop_btn = ttk.Button(btns, text="Stop", command=self._stop_play,
                                   state="disabled")
        self.stop_btn.pack(side="left", padx=4)

        self.log = scrolledtext.ScrolledText(frm, height=9, state="disabled",
                                             font=("Consolas", 9))
        self.log.grid(row=6, column=0, columnspan=3, sticky="nsew", **pad)

        ttk.Label(frm, text="Pick a folder or drag a video / folder onto this window, "
                            "then press Play.", foreground="#888888") \
            .grid(row=7, column=0, columnspan=3, sticky="w", **pad)

    # ------------------------------------------------------------- events - #

    def _pick_folder(self):
        folder = filedialog.askdirectory(title="Choose a folder of videos")
        if folder:
            self._load_folder(folder)

    def _on_dropped(self, paths):
        self._queue.put(("drop", list(paths or [])))

    def _poll(self):
        try:
            while True:
                kind, payload = self._queue.get_nowait()
                if kind == "drop":
                    for p in payload:
                        p = str(p).strip()
                        if not p:
                            continue
                        path = Path(p)
                        if path.is_dir():
                            self._load_folder(p)
                            break
                        if path.is_file():
                            if path.suffix.lower() not in VIDEO_EXTS:
                                self._append_log("Unsupported file type: " + path.name)
                                break
                            if self._check_backend_ready():
                                self._play_file(str(path))
                            break
                elif kind == "log":
                    self._append_log(payload)
                elif kind == "status":
                    self.status_var.set(payload)
                elif kind == "progress":
                    self._set_progress(payload)
                elif kind == "done":
                    self._set_running(False)
        except queue.Empty:
            pass
        try:
            self.after(120, self._poll)
        except Exception:
            pass

    def _post(self, kind, payload=None):
        try:
            self._queue.put((kind, payload))
        except Exception:
            pass

    def _load_folder(self, folder):
        folder = str(folder)
        self.folder_var.set(folder)
        self._files = []
        try:
            for p in sorted(Path(folder).iterdir()):
                if p.is_file() and p.suffix.lower() in VIDEO_EXTS:
                    self._files.append(p)
        except OSError as exc:
            self._append_log("ERROR: " + str(exc))
            self._files = []
        self._refresh()

    def _refresh(self):
        self.listbox.delete(0, "end")
        for p in self._files:
            self.listbox.insert("end", p.name)
        if self._files:
            self.listbox.selection_set(0)
        self._append_log("{} video(s) in folder.".format(len(self._files)))

    def _selected(self):
        sel = self.listbox.curselection()
        if not sel:
            return None
        idx = sel[0]
        if idx < 0 or idx >= len(self._files):
            return None
        return self._files[idx]

    def _frame_mult(self):
        return {"2x": 2, "4x": 4, "6x": 6}.get(self.mult_var.get(), 2)

    def _is_native(self):
        return self.backend_var.get() == "Native (D3D12)"

    def _apply_backend_state(self):
        native = self._is_native()
        combo = "disabled" if native else "readonly"
        chk = "disabled" if native else "normal"
        self.mode_box.config(state=combo)
        if native:
            self.mult_box.config(values=("2x", "4x"), state="readonly")
            if self.mult_var.get() not in ("2x", "4x"):
                self.mult_var.set("4x")
        else:
            self.mult_box.config(values=("2x", "4x", "6x"), state="readonly")
        self.method_box.config(state=combo)
        self.gpu_box.config(state=combo)
        self.stats_cb.config(state=chk)
        self.vsync_cb.config(state=chk)
        self.fallback_cb.config(state="normal" if native else "disabled")
        self.upscale_cb.config(state="normal")
        self.upscale_target_box.config(state="readonly" if self.upscale_var.get() else "disabled")
        self._apply_hdr_cb()
    def _apply_hdr_cb(self):
        # HDR is a native-probe feature; the checkbox stays dead in mpv mode.
        self.hdr_cb.config(
            state="normal" if (self._is_native() and getattr(self, "_hdr_available", False)) else "disabled")

    def _on_focus_in(self, event=None):
        if event is None or event.widget is self:
            self._apply_hdr_state()

    def _apply_hdr_state(self):
        try:
            hwnd = self.winfo_id() if self.winfo_exists() else None
            targets = hdr_detect.detect_hdr_targets(hwnd=hwnd)
        except Exception:
            targets = []
        active = [t for t in targets if t.get("active_color_mode") == hdr_detect.ADVANCED_COLOR_MODE_HDR]
        supported = [t for t in targets if t["hdr_supported"]]
        if active:
            self._hdr_available = True
            self._apply_hdr_cb()
            self.hdr_status_var.set(
                "HDR-active display detected ({} display(s)) - live HDR presentation".format(len(active)))
            return
        if supported:
            self._hdr_available = False
            self.hdr_var.set(False)
            self._apply_hdr_cb()
            self.hdr_status_var.set(
                "HDR supported but Windows HDR is OFF - enable HDR in Windows settings (window presents SDR now)")
            return
        self._hdr_available = False
        self.hdr_var.set(False)
        self._apply_hdr_cb()
        wgc_or_unknown = [t for t in targets if t["advanced_color_supported"]]
        if wgc_or_unknown:
            self.hdr_status_var.set(
                "Advanced-color/WCG display detected but HDR NOT confirmed - HDR unavailable")
        else:
            self.hdr_status_var.set("No active display with HDR support detected - HDR unavailable")

    def _update_target(self):
        if self._is_native():
            target = self.upscale_target_var.get()
            nmult = 4 if self._frame_mult() >= 4 else 2
            fg = "{}x RIFE interp".format(nmult) if self.frame_gen_var.get() else "no frame gen"
            if self.upscale_var.get():
                self.target_var.set("Native (D3D12): single video, {}, VSR upscale -> {}".format(fg, target))
            else:
                self.target_var.set("Native (D3D12): single video, {}, no upscale".format(fg))
            return
        mult = self._frame_mult()
        target = {2: 60, 4: 120, 6: 180}[mult]
        upscale_target = self.upscale_target_var.get()
        self.target_var.set(
            "Output window: up to {} | RIFE target: 720p/30fps -> {}fps ({}x)"
            .format(upscale_target, target, mult))

    def _check_backend_ready(self):
        if self._is_native():
            if not paths.is_native_available():
                messagebox.showinfo(
                    "Kadal Player",
                    "Native (D3D12) backend isn't available: the probe binary or bundled ffmpeg is missing. "
                    "Build it via poc/d3d12_cuda/build_one_frame_probes.ps1, or use the mpv fallback.")
                return False
            return True
        if not paths.is_installed():
            messagebox.showinfo("Kadal Player",
                                "The player stack is not installed yet. Run Setup / Update first.")
            return False
        return True

    def _play(self):
        if self._running:
            return
        file_path = self._selected()
        if file_path is None:
            messagebox.showinfo("Kadal Player", "Choose a video from the list first.")
            return
        if not self._check_backend_ready():
            return
        self._play_file(str(file_path))

    def _play_file(self, path):
        if self._running:
            return
        self._apply_hdr_state()
        self._stop = threading.Event()
        self._workerDone = threading.Event()
        self._set_running(True)
        opts = {
            "native": self._is_native(),
            "hwnd": self.winfo_id() if self.winfo_exists() else None,
            "frame_gen": self.frame_gen_var.get(),
            "hdr": self.hdr_var.get(),
            "upscale": self.upscale_var.get(),
            "upscale_target": self.upscale_target_var.get(),
            "fallback": self.fallback_var.get(),
            "mode": self.mode_var.get(),
            "frame_mult": self._frame_mult(),
            "method": self.method_var.get(),
            "gpu": self.gpu_var.get(),
            "vsync": not self.vsync_var.get(),
            "osd_stats": self.stats_var.get(),
        }
        if opts["hdr"]:
            if opts["native"]:
                self._append_log("HDR requested - native D3D12 probe: TrueHDR stage (display HDR confirmed).")
            else:
                self._append_log("HDR requested - mpv fallback path does not support HDR; playing without HDR (use Native backend).")
        if opts["upscale"] and opts["native"]:
            self._append_log("Upscale requested - native D3D12 probe: RTX Video SDK VSR -> {}".format(opts["upscale_target"]))
        self._append_log("=== Playing: " + path + " ===")
        self.status_var.set("Launching native backend..." if opts["native"] else "Launching mpv...")
        threading.Thread(target=self._worker, args=(path, opts, self._stop), daemon=True).start()

    def _stop_play(self):
        if self._running and self._stop is not None:
            self._stop.set()
            self.status_var.set("Stopping...")

    def _worker(self, path, opts, stop):
        post = self._post
        log = lambda m: post("log", m)
        try:
            if opts["native"]:
                fg = opts["frame_gen"]
                nmult = 4 if opts["frame_mult"] >= 4 else 2
                up = opts["upscale"]
                hdr = opts["hdr"]
                target = opts["upscale_target"]
                logging.getLogger(__name__).info(
                    "Starting native backend path=%s frame_gen=%s mult=%sx",
                    path, fg, nmult)
                log("Native backend (D3D12): H.264 8-bit, HEVC/VP9/AV1 8/10-bit 4:2:0 - single video - "
                    "arrow keys seek 5s (Space toggles pause) - frame gen = {} - matrix/range auto-detected"
                    .format("{}x interp".format(nmult) if fg else "off")
                    + (" - VSR upscale -> {}".format(target) if up else ""))
                rc = None
                tail = deque(maxlen=30)
                def _native_log(m):
                    line = str(m).strip()
                    if line:
                        tail.append(line)
                    log(m)
                try:
                    rc = pipeline.run_native(
                        path,
                        frame_gen=fg,
                        frame_mult=nmult,
                        hdr=hdr,
                        hwnd=opts["hwnd"],
                        upscale=up,
                        upscale_target=target,
                        log=_native_log,
                        stop_event=stop,
                    )
                except Exception as exc:
                    logging.getLogger(__name__).exception("Native backend failed for %s", path)
                    log("ERROR: native backend failed: {}".format(exc))
                if rc == 18:
                    log("Native backend stopped (probe window closed).")
                    post("status", "Stopped.")
                elif stop is not None and stop.is_set():
                    log("Native backend stopped.")
                    post("status", "Stopped.")
                elif rc == 0:
                    post("status", "Ready.")
                else:
                    if rc is not None:
                        logging.getLogger(__name__).error(
                            "Native backend exited with code %s for %s (frame_gen=%s, upscale=%s, hdr=%s)\n%s",
                            rc, path, fg, up, hdr,
                            "\n".join(tail))
                        log("Native backend exited with code {}. See log for details.".format(rc))
                    if opts["fallback"]:
                        log("Falling back to mpv...")
                        self._run_mpv(path, opts, post, stop)
                    else:
                        post("status", "Native backend failed.")
                return
            self._run_mpv(path, opts, post, stop)
        except Exception as exc:
            logging.getLogger(__name__).exception(
                "Playback failed for %s", path)
            log("ERROR: playback failed for {}: {}".format(path, exc))
            post("status", "Failed.")
        finally:
            self._workerDone.set()
            post("done", None)

    def _run_mpv(self, path, opts, post, stop):
        log = lambda m: post("log", m)
        logging.getLogger(__name__).info(
            "Starting playback path=%s frame_gen=%s multiplier=%sx "
            "model=%s upscale=%s upscale_method=%s output_target=%s "
            "renderer=%s vsync=%s",
            path, opts["frame_gen"], opts["frame_mult"],
            opts["mode"], opts["upscale"],
            opts["method"], opts["upscale_target"],
            opts["gpu"], opts["vsync"])
        rc = pipeline.run(
            path,
            frame_gen=opts["frame_gen"],
            upscale=opts["upscale"],
            upscale_method=opts["method"],
            upscale_target=opts["upscale_target"],
            mode=opts["mode"],
            frame_mult=opts["frame_mult"],
            vsync=opts["vsync"],
            backend="trt",
            gpu_api="vulkan" if opts["gpu"] == "Vulkan" else "d3d11",
            osd_stats=opts["osd_stats"],
            log=log,
            stop_event=stop,
        )
        if stop is not None and stop.is_set():
            log("mpv stopped (hard terminate, teardown skipped).")
            post("status", "Stopped.")
        elif rc == 0:
            post("status", "Ready.")
        elif (rc & 0xFFFFFFFF) == 0xC0000409:
            log("mpv closed (teardown fail-fast 0xC0000409; this is the "
                "old ORT_CUDA crash. If it recurs, make sure the backend "
                "is 'trt'.)")
            post("status", "Ready.")
        else:
            log("mpv exited with code {}. See log for details.".format(rc))
            post("status", "Playback failed (exit {}).".format(rc))

    def _setup(self):
        if self._running:
            return
        self._stop = threading.Event()
        self._workerDone = threading.Event()
        self._set_running(True)
        self.status_var.set("Setting up...")
        self._append_log("=== Setup started ===")
        threading.Thread(target=self._setup_worker, args=(self._stop,), daemon=True).start()

    def _setup_worker(self, cancel):
        post = self._post
        log = lambda m: post("log", m)
        status = lambda m: post("status", m)
        def progress(label, done, total):
            if total and total > 0:
                post("progress", min(100.0, done * 100.0 / total))
            status(label)

        try:
            ok = setup_mod.ensure_all(progress=progress, cancel=cancel, report=log)
            post("progress", 0.0)
            if ok and paths.is_installed():
                status("Setup complete. Ready to play.")
                log("Setup complete.")
            else:
                status("Setup incomplete.")
                log("Setup incomplete - check errors above.")
        except Exception as exc:
            logging.getLogger(__name__).exception("Setup failed")
            post("log", "ERROR: setup failed: {}".format(exc))
            post("status", "Setup failed.")
        finally:
            self._workerDone.set()
            post("done", None)

    def _append_log(self, msg):
        self.log.config(state="normal")
        self.log.insert("end", msg + "\n")
        lines = int(self.log.index("end-1c").split(".")[0])
        if lines > 2000:
            self.log.delete("1.0", "{}.0".format(lines - 2000))
        self.log.see("end")
        self.log.config(state="disabled")

    def _set_progress(self, value):
        if value is None:
            self.progress.config(mode="indeterminate")
            self.progress.start(15)
        else:
            self.progress.stop()
            self.progress.config(mode="determinate", value=float(value))

    def _set_running(self, running):
        self._running = running
        state = "disabled" if running else "normal"
        self.play_btn.config(state=state)
        self.setup_btn.config(state=state)
        self.stop_btn.config(state="normal" if running else "disabled")

    # -------------------------------------------- NVIDIA overlay (always off) - #

    def _ensure_overlay_disabled(self):
        """Keep the NVIDIA App overlay disabled for KadalPlayer's playback exes.

        Checks the driver profile at startup; if the suppression is missing
        (fresh install, driver update, etc.) it is re-applied through one
        elevated helper run (one UAC prompt).
        """
        if not (paths.is_installed() or paths.is_native_available()):
            return
        threading.Thread(target=self._ensure_overlay_worker, daemon=True).start()

    def _ensure_overlay_worker(self):
        try:
            state = nvidia.overlay_state()
        except Exception:
            return  # NVAPI unavailable (non-NVIDIA machine); nothing to suppress
        if state == "disabled":
            return
        self._post("log", "NVIDIA overlay is on - applying suppression "
                          "(one UAC prompt)...")
        import json as json_mod
        import time
        out = paths.tools_dir() / "nvidia_overlay_result.json"
        try:
            out.unlink()
        except OSError:
            pass
        if getattr(sys, "frozen", False):
            interpreter = sys.executable
            params = '--nvidia-overlay --off --out "{}"'.format(out)
        else:
            script = str(paths.PLAYER_DIR / "tools" / "nvidia_overlay.py")
            params = '"{}" --off --out "{}"'.format(script, out)
            # Prefer pythonw.exe so the elevated helper has no console window.
            interpreter = sys.executable
            if interpreter.lower().endswith("python.exe"):
                alt = interpreter[:-4] + "w.exe"
                if os.path.isfile(alt):
                    interpreter = alt
        try:
            import ctypes
            rc = ctypes.windll.shell32.ShellExecuteW(
                None, "runas", interpreter, params, str(paths.PLAYER_DIR), 0)
            if rc <= 32:
                raise OSError("elevation refused (code {})".format(rc))
        except Exception as exc:
            self._post("log", "NVIDIA overlay suppression not applied: " + str(exc))
            return
        deadline = time.time() + 30
        data = None
        while time.time() < deadline:
            try:
                if out.exists():
                    data = json_mod.loads(out.read_text(encoding="utf-8"))
                    break
            except (OSError, ValueError):
                pass
            time.sleep(0.2)
        if data is None:
            self._post("log", "NVIDIA overlay suppression: elevated helper gave no result.")
        elif data.get("ok"):
            self._post("log", "NVIDIA overlay suppression applied.")
        else:
            self._post("log", "NVIDIA overlay suppression failed: " +
                       str(data.get("message") or "unknown error"))

    def _on_close(self):
        if self._running and self._stop is not None:
            self._stop.set()
            self._close_wait(0)
        else:
            self.destroy()

    def _close_wait(self, tries):
        # Let the playback worker kill the child process before the GUI dies;
        # closing mid-playback would otherwise orphan mpv.exe / the probe.
        if self._workerDone.is_set() or not self._running or tries >= 25:
            self.destroy()
            return
        self.after(100, lambda: self._close_wait(tries + 1))
