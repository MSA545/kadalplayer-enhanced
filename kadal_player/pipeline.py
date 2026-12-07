"""Launch mpv with the real-time RIFE + upscale pipeline."""

import os
import queue
import subprocess
import threading
import time
from pathlib import Path

from . import paths

CREATE_NO_WINDOW = 0x08000000

MODELS = {
    "quality": 425,      # rife_v4.25
    "speed": 4251,       # rife_v4.25_lite (4171 / v4.17_lite is not installed)
}

TARGET_SIZES = {"1080p": (1920, 1080), "1440p": (2560, 1440)}

VPY_TEMPLATE = """\
import vapoursynth as vs
from vapoursynth import core

import vsmlrt
from vsmlrt import RIFE

BACKEND = {backend!r}
MULTI = {multi}
MODEL = {model}
DEVICE = {device}
FP16 = {fp16}
STREAMS = {streams}
CUDNN_BENCH = {cudnn_bench}
SR = {sr!r}
SR_MODEL = {sr_model}

if "video_in" in globals():
    clip = video_in
else:
    raise RuntimeError("this script must be run from mpv (--vf=vapoursynth)")

# mpv does not set video_in.fps (always 0/1); it passes container_fps as a
# float global instead. Fall back to clip.fps for VSPipe-style runs.
try:
    fpsnum = round(container_fps * 1000)
    fpsden = 1000
except NameError:
    fpsnum = clip.fps.numerator
    fpsden = clip.fps.denominator

# RIFE works on RGB (half float) input. mpv may feed either YUV or RGB;
# use the YUV matrix only when the input arrives as YUV.
if clip.format.color_family == vs.RGB:
    clip = core.resize.Bicubic(clip, format=vs.RGBH)
else:
    clip = core.resize.Bicubic(clip, format=vs.RGBH, matrix_in_s="709")

if BACKEND == "trt":
    backend = vsmlrt.Backend.TRT(device_id=DEVICE, fp16=FP16)
elif BACKEND == "ort":
    backend = vsmlrt.Backend.ORT_CUDA(device_id=DEVICE, fp16=FP16,
                                      num_streams=STREAMS,
                                      cudnn_benchmark=CUDNN_BENCH)
else:
    backend = vsmlrt.Backend.ORT_CPU(num_streams=1)

interp = RIFE(clip, multi=MULTI, model=MODEL, backend=backend,
              _implementation=2)

if SR == "realesr":
    # Experimental AI super-resolution in the filter chain (720p -> 1440p
    # with the 2x model). Expensive; only meant for high-end GPUs.
    interp = vsmlrt.RealESRGAN(interp, model=SR_MODEL, backend=backend)

# mpv's vapoursynth filter rejects half-float RGB output; hand it 4:2:0 8-bit.
out = core.resize.Bicubic(
    interp, format=vs.YUV420P8,
    matrix_s="709", primaries_in_s="709", transfer_in_s="709",
    chromaloc_s="left")
out = core.std.AssumeFPS(out, fpsnum=fpsnum * MULTI, fpsden=fpsden)
out.set_output()
"""


def _write_vpy(config, dest):
    dest.write_text(VPY_TEMPLATE.format(**config), encoding="utf-8")


def ensure_config():
    cfg = paths.mpv_config_dir()
    cfg.mkdir(parents=True, exist_ok=True)
    (cfg / "shaders").mkdir(parents=True, exist_ok=True)
    mpv_conf = cfg / "mpv.conf"
    if not mpv_conf.exists():
        mpv_conf.write_text(
            "vo=gpu-next\n"
            "hwdec=cuda\n"
            "video-sync=display-resample\n"
            "interpolation\n"
            "tscale=oversample\n"
            "keep-open=yes\n"
            "msg-level=all=info\n",
            encoding="utf-8")
    input_conf = cfg / "input.conf"
    input_lines = (
        "q ignore\n"
        "Q ignore\n"
        "ESC ignore\n"
        # The GUI owns quit/close (Stop button, window X). mpv-level quit
        # bindings are disabled so playback can only end through the GUI.
        "SPACE cycle pause\n"
        "F1 cycle glsl-shaders\n"
        "f cycle fullscreen\n"
        "m cycle mute\n"
    )
    if not input_conf.exists():
        input_conf.write_text(input_lines, encoding="utf-8")
    else:
        text = input_conf.read_text(encoding="utf-8")
        have = {ln.split()[0] for ln in text.splitlines() if ln.strip()}
        missing = "".join(
            ln for ln in input_lines.splitlines(keepends=True)
            if ln.split()[0] not in have)
        if missing:
            # mpv lets the last binding for a key win, so appending keeps the
            # ignores effective over any existing binds.
            input_conf.write_text(text.rstrip("\n") + "\n" + missing,
                                  encoding="utf-8")
    return cfg


STATS_LUA = r"""-- Kadal Player: minimal stats overlay. Toggle with 'i' / Ctrl+i.
-- Loads after mpv's builtin stats.lua and wins the 'i' binding.
local mp = require "mp"

local overlay = mp.create_osd_overlay("ass-events")
local shown = false
local timer = nil

local function fmt(x, d)
    if x == nil then return "-" end
    return string.format("%." .. (d or 2) .. "f", x)
end

local function fmt_time(s)
    if not s or s < 0 then return "-:--" end
    local h = math.floor(s / 3600)
    local m = math.floor((s % 3600) / 60)
    local sec = math.floor(s % 60)
    if h > 0 then return string.format("%d:%02d:%02d", h, m, sec) end
    return string.format("%d:%02d", m, sec)
end

local function gpu_info()
    local ok, passes = pcall(mp.get_property_native, "vo-passes")
    if not ok or type(passes) ~= "table" or #passes == 0 then return "n/a" end
    local last_us = passes[1] and passes[1].last
    if not last_us then return "n/a" end
    local fps = mp.get_property_number("display-fps") or 60
    local ms = last_us / 1e3
    local pct = last_us / 1e6 * fps * 100
    return string.format("%.2f ms (%.0f%% of display budget)", ms, pct)
end

local function render()
    overlay.data = string.format([[
{\an7\q2\fs18\bord1.2}KADAL PLAYER

fps:         %s (out) / %s (display)
vsync ratio: %s
drops:       %s display / %s total
render:      %s
time:        %s / %s
video:       %sx%s -> %sx%s]], fmt(mp.get_property_number("estimated-vf-fps"), 1),
        fmt(mp.get_property_number("display-fps"), 1),
        fmt(mp.get_property_number("vsync-ratio")),
        mp.get_property("drop-frame-count") or "-",
        mp.get_property("frame-drop-count") or "-",
        gpu_info(),
        fmt_time(mp.get_property_number("time-pos")),
        fmt_time(mp.get_property_number("duration")),
        mp.get_property("video-params/w") or "-",
        mp.get_property("video-params/h") or "-",
        mp.get_property("dwidth") or "-",
        mp.get_property("dheight") or "-")
    overlay:update()
end

local function toggle()
    shown = not shown
    if shown then
        render()
        timer = mp.add_periodic_timer(0.5, render)
    else
        if timer then timer:kill() timer = nil end
        overlay:remove()
    end
end

mp.add_key_binding("i", "realtime-stats", toggle)
mp.add_key_binding("Ctrl+i", "realtime-stats-alt", toggle)
"""


def _write_stats_lua():
    dest = paths.mpv_config_dir() / "stats.lua"
    if not dest.exists() or dest.read_text(encoding="utf-8") != STATS_LUA:
        dest.write_text(STATS_LUA, encoding="utf-8")
    return dest


def build_vpy_path(config):
    # Write the script next to mpv.exe and reference it by bare filename:
    # mpv's vapoursynth filter splits args on ':' so a Windows drive-letter
    # path (E:\...) can never be parsed as the script argument.
    dest = paths.mpv_dir() / "interp.vpy"
    _write_vpy(config, dest)
    return dest


def build_args(file_path, *, frame_gen=True, upscale=False,
               upscale_method="anime4k", upscale_target="1440p",
               mode="quality", frame_mult=2,
               vsync=True, backend="trt", gpu_api="d3d11",
               osd_stats=False):
    """Build the mpv command line.

    upscale_method: "anime4k" (shader chain in the renderer, default) or
                    "ai" (RealESRGAN 2x in the VapourSynth filter).
    frame_mult:     RIFE frame multiplier: 2 (30->60fps), 4 (30->120fps) or
                    6 (30->180fps). Any integer >= 2 works (vsmlrt builds
                    per-frame timestamps at i/multi); 6 runs 5 interpolation
                    passes per input frame, so it is the heaviest option.
    vsync:          False presents frames as soon as they are ready (may tear):
                    --vulkan-swap-mode=immediate on Vulkan,
                    --d3d11-sync-interval=0 on DirectX 11.
    osd_stats:      attach stats.lua so 'i' toggles an fps/render overlay.
    backend:        "trt" (TensorRT via vstrt; default) or "ort"
                    (onnxruntime CUDA). ORT 1.32.0 is a LOCAL FILE-LEVEL
                    OVERRIDE under the gitignored tools/vs/ (1.23.0 backup in
                    vsort.bak_1.23.0/), not a packaged/source change — a fresh
                    Setup/Update re-extracts the VS portable archive and
                    reverts vsort/ to 1.23.0. Standalone RIFE inference via
                    the vsort plugin is verified; full GUI seek/exit behavior
                    is not yet verified, so TRT stays the default.
    gpu_api:        Renderer backend: "d3d11" (default) or "vulkan". D3D11
                    (DirectX 11 swapchain) is the default; Vulkan can be used
                    where D3D11 misbehaves or to test the alternative path.
    """
    ensure_config()
    args = [str(paths.mpv_exe())]

    if frame_gen:
        vpy = build_vpy_path({
            "backend": backend,
            "multi": frame_mult,
            "model": MODELS[mode],
            "device": 0,
            "fp16": True,
            "streams": 4,
            "cudnn_bench": False,
            "sr": "realesr" if upscale and upscale_method == "ai" else "none",
            "sr_model": 0,  # RealESRGANv2-animevideo-xsx2 (2x, 720 -> 1440)
        })
        args += ["--vf=vapoursynth=interp.vpy"]
        # RIFE already synthesizes the requested output cadence. mpv's own
        # temporal interpolation would add another motion-estimation pass.
        args += ["--interpolation=no"]

    # AI-SR happens inside the VS filter, so it requires frame_gen. Without
    # it, fall back to the shader chain so "upscale" still does something.
    effective_method = upscale_method if frame_gen else "anime4k"
    if upscale and effective_method != "ai":
        # Keep the documented, lower-cost Anime4K chain in the intended order.
        shader_dir = paths.shaders_dir()
        shaders = [shader_dir / name for name in (
            "Anime4K_Restore_CNN_Soft_VL.glsl",
            "Anime4K_Upscale_CNN_x2_M.glsl",
        ) if (shader_dir / name).is_file()]
        if shaders:
            args += ["--glsl-shaders=" + ";".join(str(s) for s in shaders)]

    # mpv renders to its video window. Constrain the initial window to the
    # selected output class while preserving the source aspect ratio.
    if upscale and upscale_target in TARGET_SIZES:
        w, h = TARGET_SIZES[upscale_target]
        args += ["--autofit=" + "{}x{}".format(w, h)]

    if osd_stats:
        args += ["--script=" + str(_write_stats_lua()),
                 # disable the builtin stats.lua bindings so ours (loaded
                 # after) owns 'i' without a key-binding conflict
                 "--script-opts=stats-bindings=no"]

    args += [
        "--gpu-api=" + gpu_api,
        "--hwdec=cuda",
        "--msg-level=all=info",
        "--log-file=" + str(paths.tools_dir() / "mpv.log"),
        str(file_path),
    ]
    if not vsync:
        if gpu_api == "d3d11":
            args.insert(len(args) - 1, "--d3d11-sync-interval=0")
        else:
            args.insert(len(args) - 1, "--vulkan-swap-mode=immediate")
    return args


def run(file_path, *, frame_gen=True, upscale=False, upscale_method="anime4k",
        upscale_target="1440p", mode="quality", frame_mult=2,
        vsync=True, backend="trt",
        gpu_api="d3d11", osd_stats=False,
        log=None, stop_event=None):
    """Launch mpv for `file_path`. Returns when mpv exits or `stop_event` is
    set. On stop, mpv is hard-terminated (TerminateProcess) so the VS/TRT
    teardown is skipped. Never raises for mpv's own exit code."""
    args = build_args(file_path, frame_gen=frame_gen, upscale=upscale,
                      upscale_method=upscale_method, mode=mode,
                      upscale_target=upscale_target,
                      frame_mult=frame_mult, vsync=vsync, backend=backend,
                      gpu_api=gpu_api, osd_stats=osd_stats)
    env = paths.vs_env()
    vsmlrt_py = paths.find_vsmlrt_py(paths.find_vs_root() or paths.vs_root())
    if vsmlrt_py:
        py_path = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = str(vsmlrt_py.parent) + os.pathsep + py_path

    proc = subprocess.Popen(
        args, cwd=str(paths.mpv_dir()), env=env,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace",
        creationflags=CREATE_NO_WINDOW,
    )
    return _run_capture(proc, log=log, stop_event=stop_event)


def run_native(file_path, *, frame_gen=True, frame_mult=2, hdr=False, hwnd=None, upscale=False,
                 upscale_target="1440p", log=None, stop_event=None):
    """Launch the native D3D12 probe for `file_path`.

    The probe decodes and presents in its own window with WASAPI audio;
    with frame_gen=True it runs RIFE 2x/4x interp (--rife --rife-mult <2|4>). With
    with hdr=True it runs the RTX TrueHDR stage (--truehdr). Known
    limits are explicit, not silent: single video, no render API selection,
    H.264 8-bit / HEVC,VP9,AV1 8/10-bit 4:2:0. The probe plays in its own
    window with WASAPI audio (audio sync via the presentation worker): arrow
    keys seek 5s forward/backward in the probe window, Space toggles pause. The probe's matrix/range is
    auto-detected from the stream's color metadata (BT.709/limited when
    unspecified); unsupported inputs (codec/chroma/bit-depth) are rejected
    by the probe itself with an explicit failure. Returns the probe's exit
    code (never raises for the probe's own exit code).

    upscale: enables the RTX Video SDK VSR stage (--upscale <WxH>) with the
    selected output class; the probe reports VSR availability/degradation
    in its own output.

    hdr: enables the RTX Video SDK TrueHDR stage (--truehdr). Live HDR
    presentation is gated by hdr_detect: only when an active display
    confirms HDR capability is --live-hdr passed; otherwise the TrueHDR
    stage runs offscreen (verified via buffer readback) and the window
    presents SDR.
    """
    probe = paths.native_probe()
    ffmpeg_bin = paths.native_ffmpeg_bin()
    if not probe.exists():
        raise FileNotFoundError(
            "Native probe not built: {} (run build_one_frame_probes.ps1)".format(probe))
    if not ffmpeg_bin.is_dir():
        raise FileNotFoundError("Bundled FFmpeg bin missing: {}".format(ffmpeg_bin))
    abs_path = str(Path(file_path).resolve())
    args = [str(probe), abs_path, "auto", "auto"]
    if frame_gen:
        args += ["--rife", "--rife-mult", "4" if frame_mult >= 4 else "2"]
    if upscale:
        res = TARGET_SIZES.get(upscale_target)
        if res:
            args += ["--upscale", "{}x{}".format(*res)]
        else:
            if log:
                log("Native upscale skipped: unknown target {!r} (expected one of {})".format(
                            upscale_target, ", ".join(TARGET_SIZES)))

    try:
        from . import hdr_detect
        live = hdr_detect.hdr_active(hwnd=hwnd)
    except Exception:
        live = False
    if live:
        args.append("--display-hdr")
    if hdr:
        args.append("--truehdr")
        if live:
            args.append("--live-hdr")
        if log:
            if live:
                log("HDR enabled: live HDR presentation (display has HDR active).")
            else:
                log("HDR enabled: TrueHDR stage offscreen (display does not have HDR active) - window presents SDR.")
    env = dict(os.environ)
    env["PATH"] = str(ffmpeg_bin) + os.pathsep + env.get("PATH", "")
    proc = subprocess.Popen(
        args, cwd=str(paths.native_probe_dir()), env=env,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, encoding="utf-8", errors="replace",
        creationflags=CREATE_NO_WINDOW,
    )
    return _run_capture(proc, log=log, stop_event=stop_event)


def _run_capture(proc, *, log=None, stop_event=None):
    """Stream a subprocess's combined stdout/stderr to `log` and wait for it.

    On stop_event, the process is hard-terminated (TerminateProcess) so
    teardown is skipped. Returns the process exit code."""
    lines = queue.Queue()

    def _pump():
        try:
            for line in proc.stdout:
                lines.put(line.rstrip())
        finally:
            lines.put(None)

    threading.Thread(target=_pump, daemon=True).start()

    killed = False
    killed_at = None
    while True:
        if stop_event is not None and stop_event.is_set() and not killed:
            killed = True
            killed_at = time.monotonic()
            try:
                proc.kill()
            except OSError:
                pass
        try:
            line = lines.get(timeout=0.2)
        except queue.Empty:
            # After a kill, stop waiting on the pump once the process is gone
            # and a short drain grace has passed: a grandchild holding the
            # stdout pipe would otherwise keep _pump blocked forever.
            if killed and proc.poll() is not None \
                    and time.monotonic() - killed_at > 1.0:
                break
            continue
        if line is None:
            break
        if line and log:
            log(line)
    proc.wait()
    return proc.returncode
