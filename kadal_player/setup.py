"""One-time setup: download + extract the real-time player stack.

Components (all local, no installers):
  - 7zr.exe              7-Zip reduced console extractor (~0.6 MB)
  - mpv                  shinchiro mpv-winbuild-cmake (includes the
                         vapoursynth video filter) (~34 MB, ~126 MB extracted)
  - vapoursynth_portable 25H1.1p cpu+cuda from AmusementClub/tools
                         (VapourSynth + embedded Python + vs-mlrt with
                         ORT_CUDA/TRT backends + RIFE models + LSMASH)
                         (~3.4 GB in two split volumes)
  - Anime4K shaders      real-time GPU upscaling for mpv

Everything is written under <player>/tools/.
"""

import hashlib
import os
import shutil
import subprocess
import urllib.request
import urllib.error
from pathlib import Path

from . import paths

CREATE_NO_WINDOW = 0x08000000
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/124.0 Safari/537.36")

MPV_URL = ("https://github.com/shinchiro/mpv-winbuild-cmake/releases/"
           "download/20261204/mpv-x86_64-20261204-git-97f1d50712.7z")
VS_BASE = ("https://github.com/AmusementClub/tools/releases/"
           "download/2025H1p/vapoursynth_portable_25H1.1p_cpu+cuda.7z")
VS_001_URL = VS_BASE + ".001"
VS_002_URL = VS_BASE + ".002"

SHADERS = [
    "Restore/Anime4K_Restore_CNN_Soft_VL.glsl",
    "Upscale/Anime4K_Upscale_CNN_x2_M.glsl",
]
SHADER_BASE = "https://raw.githubusercontent.com/bloc97/Anime4K/master/glsl/"

MODEL_URL = ("https://github.com/AmusementClub/vs-mlrt/releases/"
             "download/external-models/rife_v4.25.7z")

EXPECTED_SHA256 = {
    "7zr.exe": "256feca8e274e5da655e2a284fabafd9f554365eb164862089dacd4e8276d282",
    "mpv.7z": "6c80424a11a5efd1f08b2a444af4111eec2d480ee5eef0992c2103d5058a9325",
    "vs.7z.001": "17c70f0836fb497b70993a09759e6368ae218b0272a66f1bb4d5d31377aee64f",
    "vs.7z.002": "ec8315c7ad647334bc9b76bed5ca65b21a4f774dadb5dda5814518a9a25d9663",
    "rife_v4.25.7z": "172fe975c1775134bb87108e4ec6d1a89e861cc5d3be2ac23bf08afe5ed626b8",
    "Anime4K_Restore_CNN_Soft_VL.glsl": "094334b0e20c1a201fe4941c7c68de72451e5aee9efb5524d7fb82b12dca64b9",
    "Anime4K_Upscale_CNN_x2_M.glsl": "716e02098a68f0d648761f2b96b4dd139e1cb09b174bb369fca3aa34328fff7e",
}

ORT_DLLS = (
    "onnxruntime.dll",
    "onnxruntime_providers_cuda.dll",
    "onnxruntime_providers_shared.dll",
)
def bundle_ort(report=None, bundled_dir=None, dest_dir=None, vs=None):
    """Install the bundled ORT 1.32.0 DLLs over the VapourSynth portable's
    ORT (1.23.0, incompatible with the native probe's GetApi(32)).

    No-op when no bundled ORT DLL exists (plain dev checkout with only
    headers, or the dev repo whose VS tree already carries its own ORT).
    Raises RuntimeError when any bundled DLL exists but one is missing."""
    src_dir = bundled_dir or (paths.PLAYER_DIR / "poc" / "toolchain" / "ort")
    if not any((src_dir / n).exists() for n in ORT_DLLS):
        return True
    vs = vs or paths.find_vs_root() or (paths.vs_root() / "vapoursynth")
    dest = dest_dir or (vs / "vapoursynth64" / "plugins" / "vsort")
    dest.mkdir(parents=True, exist_ok=True)
    missing = [name for name in ORT_DLLS if not (src_dir / name).exists()]
    if missing:
        raise RuntimeError(
            "Bundled ORT {} missing from {} - native probe cannot run".format(missing[0], src_dir))
    staged = []
    try:
        for name in ORT_DLLS:
            tmp = dest / (name + ".tmp")
            staged.append((tmp, dest / name))
            shutil.copyfile(src_dir / name, tmp)
        for tmp, target in staged:
            tmp.replace(target)
    except Exception:
        for tmp, _ in staged:
            tmp.unlink(missing_ok=True)
        raise
    if report:
        report("  ORT 1.32.0 DLLs installed into {}".format(dest))
    return True

def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def _verify_sha256(path, expected, label=""):
    if not expected:
        return True
    actual = _sha256_file(path)
    if actual != expected.lower():
        raise RuntimeError(
            "SHA-256 mismatch for {}: expected {}..., got {}...".format(
                label or Path(path).name, expected[:16], actual[:16]))
    return True


def _download(url, dest, progress=None, cancel=None, label="", _retry=False, expected_sha256=None):
    """Stream `url` into a .part temp file, verify SHA-256 if given, and rename
    atomically on completion. Resumes partial .part files. Raises on failure."""
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_name(dest.name + ".part")
    resume = part.stat().st_size if part.exists() else 0

    req = urllib.request.Request(url, headers={"User-Agent": UA})
    if resume:
        req.add_header("Range", "bytes={}-".format(resume))

    try:
        try:
            resp = urllib.request.urlopen(req, timeout=60)
        except urllib.error.HTTPError as exc:
            # 416 with a Range: either the file is already complete or .part is stale/oversized.
            served = (exc.headers.get("Content-Range") or "").rsplit("/", 1)[-1].strip()
            if exc.code == 416 and resume:
                if served == str(resume):
                    try:
                        _verify_sha256(part, expected_sha256, label)
                    except RuntimeError:
                        part.unlink(missing_ok=True)
                        if not _retry:
                            return _download(url, dest, progress, cancel, label, _retry=True, expected_sha256=expected_sha256)
                        raise
                    part.replace(dest)
                    if progress:
                        progress(label, resume, resume)
                    return True
                if not _retry:
                    part.unlink(missing_ok=True)
                    return _download(url, dest, progress, cancel, label, _retry=True, expected_sha256=expected_sha256)
            if progress:
                progress(label, 0, -1)
            raise
        with resp:
            r = resp
            total = r.headers.get("Content-Length")
            total = int(total) if total else None
            if r.status == 206:
                cr = (r.headers.get("Content-Range") or "").strip()
                start_str = cr[6:].split("-", 1)[0].strip() if cr.lower().startswith("bytes ") else ""
                if start_str != str(resume):
                    r.close()
                    part.unlink(missing_ok=True)
                    if not _retry:
                        return _download(url, dest, progress, cancel, label, _retry=True, expected_sha256=expected_sha256)
                    raise RuntimeError("Content-Range mismatch on resume: {!r} (expected start {})".format(cr, resume))
                have = resume
                # Content-Length on 206 is the remaining bytes, not the total.
                if total:
                    total = resume + total
                mode = "ab"
            else:
                have = 0
                mode = "wb"
            block = 1 << 20
            with open(part, mode) as f:
                while True:
                    if cancel is not None and cancel.is_set():
                        raise RuntimeError("setup cancelled")
                    chunk = r.read(block)
                    if not chunk:
                        break
                    f.write(chunk)
                    have += len(chunk)
                    if progress:
                        progress(label, have, total or 0)
            if total and have < total:
                raise urllib.error.URLError("incomplete download: {} / {}".format(have, total))
            try:
                _verify_sha256(part, expected_sha256, label)
            except RuntimeError:
                part.unlink(missing_ok=True)
                if mode == "ab" and not _retry:
                    return _download(url, dest, progress, cancel, label, _retry=True, expected_sha256=expected_sha256)
                raise
            part.replace(dest)
    except Exception:
        if progress:
            progress(label, 0, -1)
        raise
    if progress:
        progress(label, have, total or have)
    return True


def _extract(seven_zr, archive, dest, progress=None, cancel=None, marker=None):
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    if marker is None:
        marker = dest / paths.EXTRACTING_MARKER
    marker = Path(marker)
    marker.touch()
    if progress:
        progress("Extracting {}".format(archive.name), 0, 0)
    cmd = [str(seven_zr), "x", str(archive), "-o" + str(dest), "-y"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding="utf-8", errors="replace",
                            creationflags=CREATE_NO_WINDOW)
    for _line in proc.stdout:
        if cancel is not None and cancel.is_set():
            proc.kill()
            proc.wait()
            raise RuntimeError("setup cancelled")
    proc.wait()
    if progress:
        progress("Extracted {}".format(archive.name), 1, 1)
    if proc.returncode == 0:
        marker.unlink(missing_ok=True)
    return proc.returncode == 0


def _shader_dest(name):
    p = paths.shaders_dir() / Path(name).name
    p.parent.mkdir(parents=True, exist_ok=True)
    return p


def _ensure_verified(url, dest, sha_key, progress=None, cancel=None, label="", min_size=1):
    dest = Path(dest)
    expected = EXPECTED_SHA256.get(sha_key)
    if dest.exists() and dest.stat().st_size >= min_size:
        if not expected or _sha256_file(dest) == expected.lower():
            return dest
        dest.unlink(missing_ok=True)
    _download(url, dest, progress, cancel, label, expected_sha256=expected)
    return dest


def ensure_7zr(progress=None, cancel=None):
    exe = paths.seven_zr()
    return _ensure_verified("https://www.7-zip.org/a/7zr.exe", exe, "7zr.exe",
                            progress, cancel, "7-Zip extractor", min_size=1000)


def ensure_mpv(progress=None, cancel=None):
    dl = paths.download_dir()
    arc = dl / "mpv.7z"
    if not paths.mpv_exe().exists() or (paths.mpv_dir() / paths.EXTRACTING_MARKER).exists():
        _ensure_verified(MPV_URL, arc, "mpv.7z", progress, cancel, "mpv player", min_size=1000)
        # The shinchiro build repack places mpv.exe at the archive root, so
        # extract into tools\mpv\ (paths.mpv_dir()) to get the layout that
        # paths.mpv_exe() / README expect: tools\mpv\mpv.exe.
        if not _extract(paths.seven_zr(), arc, paths.mpv_dir(), progress, cancel):
            arc.unlink(missing_ok=True)
            raise RuntimeError("mpv extraction failed (removed corrupt archive)")
    return paths.mpv_exe()


def _normalize_pyd_layout(vs):
    r"""Ensure vapoursynth.cp311-win_amd64.pyd lives at the VS root only.

    The AmusementClub portable archive ships the module inside Lib\, but
    python311.pth lists Lib before '.' (the root), so the Lib copy wins the
    import. Loading it from Lib\ breaks VSScript init when mpv runs with a
    cwd outside the VS root (mpv fails with "Failed to initialize VapourSynth
    VSScript library: Last error unknown"; VSPipe hides this because its exe
    sits inside the VS root). The known-good layout keeps the .pyd at the
    root only, next to VapourSynth.dll / VSScript.dll.
    """
    pyd = "vapoursynth.cp311-win_amd64.pyd"
    root_pyd, lib_pyd = vs / pyd, vs / "Lib" / pyd
    if not root_pyd.exists() and lib_pyd.exists():
        lib_pyd.rename(root_pyd)
    elif root_pyd.exists() and lib_pyd.exists():
        lib_pyd.unlink()
    return root_pyd.exists()


def ensure_vapoursynth(progress=None, cancel=None):
    dl = paths.download_dir()
    p1, p2 = dl / "vs.7z.001", dl / "vs.7z.002"
    root = paths.vs_root()
    found = paths.find_vs_root()
    if found is not None and not (root / paths.EXTRACTING_MARKER).exists():
        _normalize_pyd_layout(found)
        return found

    _ensure_verified(VS_001_URL, p1, "vs.7z.001", progress, cancel, "VapourSynth (part 1/2)", min_size=1000)
    _ensure_verified(VS_002_URL, p2, "vs.7z.002", progress, cancel, "VapourSynth (part 2/2)", min_size=1000)

    if not _extract(paths.seven_zr(), p1, root, progress, cancel):
        p1.unlink(missing_ok=True)
        p2.unlink(missing_ok=True)
        raise RuntimeError("VapourSynth extraction failed (removed corrupt archives)")
    found = paths.find_vs_root()
    if found is None:
        raise RuntimeError("VapourSynth extraction did not produce a VSScript.dll")
    _normalize_pyd_layout(found)
    return found


def ensure_rife_model(vs, progress=None, cancel=None):
    marker = paths.vs_root() / paths.RIFE_EXTRACTING_MARKER
    model = paths.find_rife_model(vs)
    if model is not None and not marker.exists():
        return model
    # Fallback: download the v4.25 model and place it next to the vsort plugin.
    plugins = None
    for name in ("vsort.dll", "vstrt.dll", "vsmlrt.dll"):
        hits = list(vs.rglob(name))
        if hits:
            plugins = hits[0].parent
            break
    if plugins is None:
        raise RuntimeError("could not locate vs-mlrt plugin folder")
    dl = paths.download_dir() / "rife_v4.25.7z"
    _ensure_verified(MODEL_URL, dl, "rife_v4.25.7z", progress, cancel, "RIFE model", min_size=1000)
    if not _extract(paths.seven_zr(), dl, plugins, progress, cancel, marker=marker):
        dl.unlink(missing_ok=True)
        raise RuntimeError("RIFE model extraction failed (removed corrupt archive)")
    model = paths.find_rife_model(vs)
    if model is None:
        raise RuntimeError("RIFE model missing after extraction")
    return model


def ensure_shaders(progress=None, cancel=None):
    out = []
    for rel in SHADERS:
        url = SHADER_BASE + rel
        name = Path(rel).name
        dest = _shader_dest(rel)
        _ensure_verified(url, dest, name, progress, cancel, "shader " + name, min_size=100)
        out.append(dest)
    return out


def ensure_all(progress=None, cancel=None, report=None):
    """Run the full setup. Raises on failure. Returns True when the stack is ready."""
    ensure_7zr(progress, cancel)
    ensure_mpv(progress, cancel)
    vs = ensure_vapoursynth(progress, cancel)
    ensure_rife_model(vs, progress, cancel)
    ensure_shaders(progress, cancel)
    bundle_ort(report=report, vs=vs)
    return True
