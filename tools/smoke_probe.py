"""Automated smoke-test harness for KadalPlayer native D3D12 probe + Python wiring.

Usage:
    python tools/smoke_probe.py [--video PATH] [--skip-gpu]

Covers:
  1. Python pipeline.run_native hwnd forwarding to hdr_detect.hdr_active.
  2. Probe CLI argument validation (exit code 2 on invalid args).
  3. Live GPU baseline playback (NVDEC -> D3D12, colorCheck=PASS, Present HRESULT 0).
  4. Live GPU RIFE 2x + RTX VSR 1440p (RIFE verified, VSR readback PASS, clean close rc=18).
"""

import argparse
import os
import re
import subprocess
import sys
import time
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parent.parent
if str(REPO) not in sys.path:
    sys.path.insert(0, str(REPO))

from kadal_player import hdr_detect, paths, pipeline

DEFAULT_VIDEO = REPO / "poc" / "assets" / "nvdec-h264-640x360.mp4"


def _probe_env():
    env = dict(os.environ)
    ff = paths.native_ffmpeg_bin()
    if ff.is_dir():
        env["PATH"] = str(ff) + os.pathsep + env.get("PATH", "")
    return env


def _close_probe_window(pid, timeout=3.0):
    """Send WM_CLOSE to the probe's top-level window (graceful user close -> rc=18)."""
    if os.name != "nt":
        return
    import ctypes
    from ctypes import wintypes

    user32 = ctypes.windll.user32
    WM_CLOSE = 0x0010
    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def _cb(hwnd, _lp):
        proc_id = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(proc_id))
        if proc_id.value == pid and user32.IsWindowVisible(hwnd):
            user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
        return True

    user32.EnumWindows(WNDENUMPROC(_cb), 0)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        time.sleep(0.1)


def _run_probe(extra_args, wait_pattern, timeout=18.0, settle_s=1.0):
    """Launch native probe, wait for wait_pattern in stdout/stderr, then close cleanly."""
    probe = paths.native_probe()
    cmd = [str(probe)] + extra_args
    proc = subprocess.Popen(
        cmd,
        cwd=str(paths.native_probe_dir()),
        env=_probe_env(),
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    lines = []
    matched = False
    deadline = time.monotonic() + timeout
    try:
        # Read incrementally on a reader thread so we can enforce timeout cleanly.
        import queue
        import threading

        q = queue.Queue()

        def _reader():
            try:
                for line in proc.stdout:
                    q.put(line)
            finally:
                q.put(None)

        t = threading.Thread(target=_reader, daemon=True)
        t.start()
        pat = re.compile(wait_pattern)
        eof = False
        while time.monotonic() < deadline:
            try:
                item = q.get(timeout=0.1)
            except queue.Empty:
                if proc.poll() is not None:
                    break
                continue
            if item is None:
                eof = True
                break
            lines.append(item)
            if pat.search(item):
                matched = True
                break

        if matched and proc.poll() is None:
            time.sleep(settle_s)
            _close_probe_window(proc.pid, timeout=0.5)
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2.0)

        if not eof:
            drain_until = time.monotonic() + 2.0
            while time.monotonic() < drain_until:
                try:
                    item = q.get(timeout=0.1)
                except queue.Empty:
                    if proc.poll() is not None:
                        break
                    continue
                if item is None:
                    break
                lines.append(item)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=2.0)

    return proc.returncode, "".join(lines)


class NativeProbeSmokeTests(unittest.TestCase):
    video_path = None
    skip_gpu = False

    def test_01_pipeline_hwnd_forwarding(self):
        seen = []

        def fake_hdr(hwnd=None):
            seen.append(hwnd)
            return False

        class FakeProc:
            returncode = 0
            stdout = iter([])

            def wait(self):
                return 0

            def kill(self):
                pass

        fake_probe = mock.MagicMock()
        fake_probe.exists.return_value = True
        fake_probe.__str__.return_value = "fake_probe.exe"
        fake_ffmpeg = mock.MagicMock()
        fake_ffmpeg.is_dir.return_value = True
        fake_ffmpeg.__str__.return_value = "fake_ffmpeg_bin"

        with mock.patch.object(paths, "native_probe", return_value=fake_probe), \
             mock.patch.object(paths, "native_ffmpeg_bin", return_value=fake_ffmpeg), \
             mock.patch.object(hdr_detect, "hdr_active", side_effect=fake_hdr), \
             mock.patch.object(pipeline.subprocess, "Popen", return_value=FakeProc()):
            pipeline.run_native("dummy.mp4", frame_gen=False, hdr=False, hwnd=424242)
            pipeline.run_native("dummy.mp4", frame_gen=False, hdr=False)

        self.assertEqual(seen, [424242, None])

    def test_02_cli_rejects_invalid_args(self):
        probe = paths.native_probe()
        if not probe.exists():
            self.skipTest(f"probe not built: {probe}")
        res = subprocess.run(
            [str(probe)],
            cwd=str(paths.native_probe_dir()),
            env=_probe_env(),
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertIn("Usage:", res.stderr)

    def test_03_live_baseline_nvdec_present(self):
        if self.skip_gpu:
            self.skipTest("--skip-gpu")
        self.assertTrue(
            self.video_path and self.video_path.is_file(),
            f"sample video missing: {self.video_path}",
        )
        self.assertTrue(paths.is_native_available(), "native probe or ffmpeg missing")

        rc, out = _run_probe(
            [str(self.video_path), "auto", "auto"],
            wait_pattern=r"Presented first NVDEC frame:",
            timeout=15.0,
            settle_s=1.0,
        )
        self.assertIn(rc, (0, 18), f"unexpected rc={rc}\n{out}")
        self.assertIn("colorCheck=PASS", out)
        self.assertIn("Present HRESULT: 0x00000000", out)

    def test_04_live_rife_2x_and_vsr_1440p(self):
        if self.skip_gpu:
            self.skipTest("--skip-gpu")
        self.assertTrue(
            self.video_path and self.video_path.is_file(),
            f"sample video missing: {self.video_path}",
        )
        self.assertTrue(paths.is_native_available(), "native probe or ffmpeg missing")

        rc, out = _run_probe(
            [str(self.video_path), "auto", "auto", "--rife", "--upscale", "2560x1440"],
            wait_pattern=r"RIFE output verified",
            timeout=20.0,
            settle_s=1.2,
        )
        self.assertIn(rc, (0, 18), f"unexpected rc={rc}\n{out}")
        self.assertIn("colorCheck=PASS", out)
        self.assertIn("RIFE output verified", out)
        self.assertRegex(out, r"RTX VSR readback check:.*result=PASS")
        self.assertIn("Present HRESULT: 0x00000000", out)
        # release() only logs on teardown failure; a clean close must be silent.
        self.assertNotIn("RTX NGX: release", out)


def main():
    p = argparse.ArgumentParser(description="KadalPlayer native probe smoke test harness")
    p.add_argument("--video", type=Path, default=Path(os.environ.get("KADAL_TEST_VIDEO", str(DEFAULT_VIDEO))))
    p.add_argument("--skip-gpu", action="store_true", help="Run non-GPU checks only")
    args, rest = p.parse_known_args()
    NativeProbeSmokeTests.video_path = args.video
    NativeProbeSmokeTests.skip_gpu = args.skip_gpu
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(NativeProbeSmokeTests)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)


if __name__ == "__main__":
    main()
