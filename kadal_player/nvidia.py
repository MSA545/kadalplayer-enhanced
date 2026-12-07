"""Per-application NVIDIA overlay suppression for mpv (NVAPI DRS).

The NVIDIA App / GeForce overlay treats mpv's Vulkan/D3D init as a "game" and
pops its HUD on top of playback. NVIDIA exposes no "don't treat me as a game"
switch, so the working mechanism (the one NVIDIA Profile Inspector uses) is a
per-executable driver profile:

    settingId 0x809D5F60   "NVIDIA App Overlay - Flags" (formerly ShadowPlay)
    value     0x10000000   -> disable NVIDIA App statistics/overlay for that
                             executable only (everything else keeps its overlay)

This module keeps a profile named "KadalPlayer" that lists mpv.exe and
carries that setting. Writing the profile database needs an elevated process
(one UAC prompt); reading it does not.

Implementation is a pure ctypes port of the NVAPI DRS calls from the official
SDK headers (nvapi.h / nvapi_interface.h / nvapi_lite_common.h). All functions
are resolved through the driver's own nvapi64.dll (System32) via
nvapi_QueryInterface(functionId); nothing is bundled or installed.
"""

import ctypes
import os
from ctypes import (
    CFUNCTYPE, POINTER, Structure, Union, byref, cast, c_char_p, c_int32,
    c_uint8, c_uint16, c_uint32, c_uint64, c_void_p, sizeof,
)

from . import paths

# --------------------------------------------------------------------------
# NVAPI constants (nvapi_lite_common.h)
# --------------------------------------------------------------------------

NVAPI_OK = 0
NVAPI_SETTING_NOT_FOUND = -160
NVAPI_PROFILE_NOT_FOUND = -163
NVAPI_PROFILE_NAME_IN_USE = -164
NVAPI_EXECUTABLE_NOT_FOUND = -166
NVAPI_EXECUTABLE_ALREADY_IN_USE = -167
NVAPI_EXECUTABLE_PATH_IS_AMBIGUOUS = -182

# Function IDs (nvapi_interface.h)
ID_INITIALIZE = 0x0150E828
ID_GET_ERROR_MESSAGE = 0x6C2D048C
ID_DRS_CREATE_SESSION = 0x0694D52E
ID_DRS_DESTROY_SESSION = 0xDAD9CFF8
ID_DRS_LOAD_SETTINGS = 0x375DBD6B
ID_DRS_SAVE_SETTINGS = 0xFCBC7E14
ID_DRS_CREATE_PROFILE = 0xCC176068
ID_DRS_DELETE_PROFILE = 0x17093206
ID_DRS_GET_PROFILE_INFO = 0x61CD6FD6
ID_DRS_FIND_PROFILE_BY_NAME = 0x7E4A9A0B
ID_DRS_CREATE_APPLICATION = 0x4347A9DE
ID_DRS_DELETE_APPLICATION = 0x2C694BC6
ID_DRS_FIND_APPLICATION_BY_NAME = 0xEEE566B2
ID_DRS_SET_SETTING = 0x577DD202
ID_DRS_GET_SETTING = 0x73BF8338
ID_DRS_DELETE_PROFILE_SETTING = 0xE4A26362

# DRS enums (nvapi.h)
NVDRS_DWORD_TYPE = 0
NVDRS_CURRENT_PROFILE_LOCATION = 0

# Our profile + setting
PROFILE_NAME = "KadalPlayer"
SETTING_OVERLAY_FLAGS = 0x809D5F60      # "NVIDIA App Overlay - Flags"
OVERLAY_FLAGS_DISABLE_STATS = 0x10000000  # disable NVIDIA App overlay/stats

NVAPI_UNICODE_STRING_MAX = 2048
NVAPI_BINARY_DATA_MAX = 4096


class NvapiError(RuntimeError):
    """NVAPI failure with an optional NvAPI status code."""

    def __init__(self, message, code=None):
        self.code = code
        if code is not None:
            message = "{} (NvAPI status {})".format(message, code)
        super().__init__(message)


# --------------------------------------------------------------------------
# DRS structs (nvapi.h) - exact C layouts
# --------------------------------------------------------------------------

class _NVDRS_BINARY_SETTING(Structure):
    _pack_ = 4
    _fields_ = [
        ("valueLength", c_uint32),
        ("valueData", c_uint8 * NVAPI_BINARY_DATA_MAX),
    ]


class _NVDRS_SETTING_UNION(Union):
    _pack_ = 4
    _fields_ = [
        ("u32", c_uint32),
        ("binary", _NVDRS_BINARY_SETTING),
        ("wsz", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("u64", c_uint64),
    ]


class NVDRS_SETTING(Structure):
    """NVDRS_SETTING_V1 (pragma pack 4)."""
    _pack_ = 4
    _fields_ = [
        ("version", c_uint32),
        ("settingName", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("settingId", c_uint32),
        ("settingType", c_int32),
        ("settingLocation", c_int32),
        ("isCurrentPredefined", c_uint32),
        ("isPredefinedValid", c_uint32),
        ("predefined", _NVDRS_SETTING_UNION),
        ("current", _NVDRS_SETTING_UNION),
    ]


class NVDRS_APPLICATION(Structure):
    """NVDRS_APPLICATION_V4."""
    _pack_ = 8
    _fields_ = [
        ("version", c_uint32),
        ("isPredefined", c_uint32),
        ("appName", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("userFriendlyName", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("launcher", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("fileInFolder", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("flags", c_uint32),  # isMetro:1, isCommandLine:1, reserved:30
        ("commandLine", c_uint16 * NVAPI_UNICODE_STRING_MAX),
    ]


class NVDRS_PROFILE(Structure):
    """NVDRS_PROFILE_V1."""
    _pack_ = 8
    _fields_ = [
        ("version", c_uint32),
        ("profileName", c_uint16 * NVAPI_UNICODE_STRING_MAX),
        ("gpuSupport", c_uint32),  # 32 one-bit fields, opaque here
        ("isPredefined", c_uint32),
        ("numOfApps", c_uint32),
        ("numOfSettings", c_uint32),
    ]


# MAKE_NVAPI_VERSION(type, ver) = sizeof(type) | (ver << 16)
NVDRS_SETTING_VER = sizeof(NVDRS_SETTING) | (1 << 16)
NVDRS_APPLICATION_VER = sizeof(NVDRS_APPLICATION) | (4 << 16)
NVDRS_PROFILE_VER = sizeof(NVDRS_PROFILE) | (1 << 16)

# ---- function prototypes --------------------------------------------------

_STATUS = c_int32
_P_VOID = c_void_p

F_INIT = CFUNCTYPE(_STATUS)
# NvAPI_GetErrorMessage(NvAPI_Status nr, NvAPI_ShortString szDesc /* char[64] */)
F_GET_ERROR_MESSAGE = CFUNCTYPE(_STATUS, _STATUS, c_char_p)
F_DRS_CREATE_SESSION = CFUNCTYPE(_STATUS, POINTER(_P_VOID))
F_DRS_DESTROY_SESSION = CFUNCTYPE(_STATUS, _P_VOID)
F_DRS_LOAD_SETTINGS = CFUNCTYPE(_STATUS, _P_VOID)
F_DRS_SAVE_SETTINGS = CFUNCTYPE(_STATUS, _P_VOID)
F_DRS_CREATE_PROFILE = CFUNCTYPE(_STATUS, _P_VOID, POINTER(NVDRS_PROFILE),
                                 POINTER(_P_VOID))
F_DRS_DELETE_PROFILE = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID)
F_DRS_GET_PROFILE_INFO = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID,
                                   POINTER(NVDRS_PROFILE))
F_DRS_FIND_PROFILE_BY_NAME = CFUNCTYPE(_STATUS, _P_VOID,
                                       POINTER(c_uint16), POINTER(_P_VOID))
F_DRS_CREATE_APPLICATION = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID,
                                     POINTER(NVDRS_APPLICATION))
F_DRS_DELETE_APPLICATION = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID,
                                     POINTER(c_uint16))
F_DRS_FIND_APPLICATION_BY_NAME = CFUNCTYPE(
    _STATUS, _P_VOID, POINTER(c_uint16), POINTER(_P_VOID),
    POINTER(NVDRS_APPLICATION))
F_DRS_SET_SETTING = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID,
                              POINTER(NVDRS_SETTING))
F_DRS_GET_SETTING = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID, c_uint32,
                              POINTER(NVDRS_SETTING))
F_DRS_DELETE_PROFILE_SETTING = CFUNCTYPE(_STATUS, _P_VOID, _P_VOID, c_uint32)

_PROTO = {
    ID_INITIALIZE: F_INIT,
    ID_GET_ERROR_MESSAGE: F_GET_ERROR_MESSAGE,
    ID_DRS_CREATE_SESSION: F_DRS_CREATE_SESSION,
    ID_DRS_DESTROY_SESSION: F_DRS_DESTROY_SESSION,
    ID_DRS_LOAD_SETTINGS: F_DRS_LOAD_SETTINGS,
    ID_DRS_SAVE_SETTINGS: F_DRS_SAVE_SETTINGS,
    ID_DRS_CREATE_PROFILE: F_DRS_CREATE_PROFILE,
    ID_DRS_DELETE_PROFILE: F_DRS_DELETE_PROFILE,
    ID_DRS_GET_PROFILE_INFO: F_DRS_GET_PROFILE_INFO,
    ID_DRS_FIND_PROFILE_BY_NAME: F_DRS_FIND_PROFILE_BY_NAME,
    ID_DRS_CREATE_APPLICATION: F_DRS_CREATE_APPLICATION,
    ID_DRS_DELETE_APPLICATION: F_DRS_DELETE_APPLICATION,
    ID_DRS_FIND_APPLICATION_BY_NAME: F_DRS_FIND_APPLICATION_BY_NAME,
    ID_DRS_SET_SETTING: F_DRS_SET_SETTING,
    ID_DRS_GET_SETTING: F_DRS_GET_SETTING,
    ID_DRS_DELETE_PROFILE_SETTING: F_DRS_DELETE_PROFILE_SETTING,
}


def _set_wstr(buf, value):
    """Write a Python str into a NvAPI_UnicodeString buffer (null terminated)."""
    if value:
        data = value.encode("utf-16-le")
        n = min(len(data) // 2, NVAPI_UNICODE_STRING_MAX - 1)
        ctypes.memmove(buf, data[: n * 2], n * 2)
        buf[n] = 0
    else:
        buf[0] = 0


# --------------------------------------------------------------------------
# NVAPI session
# --------------------------------------------------------------------------

class _NVAPI:
    """Lazily-loaded wrapper around the driver's nvapi64.dll (DRS subset)."""

    _instance = None

    def __init__(self):
        system32 = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"),
                                "System32")
        dll_path = os.path.join(system32, "nvapi64.dll")
        try:
            self._dll = ctypes.WinDLL(dll_path)
        except OSError as exc:
            raise NvapiError(
                "could not load {} (no NVIDIA driver?)".format(dll_path)) \
                from exc
        self._qi = self._dll.nvapi_QueryInterface
        self._qi.restype = c_void_p
        self._qi.argtypes = [c_uint32]
        self._fn = {}
        self._init_done = False

    def _resolve(self, fid):
        fn = self._fn.get(fid)
        if fn is None:
            addr = self._qi(fid)
            if not addr:
                raise NvapiError("NvAPI function id {:#x} not available "
                                 "(driver too old?)".format(fid))
            fn = cast(addr, _PROTO[fid])
            self._fn[fid] = fn
        return fn

    # -- lifecycle ---------------------------------------------------------

    def initialize(self):
        if not self._init_done:
            rc = self._resolve(ID_INITIALIZE)()
            if rc != NVAPI_OK:
                # No NVIDIA display driver / GPU driving a display.
                raise NvapiError("NvAPI_Initialize failed", rc)
            self._init_done = True

    def error_text(self, code):
        buf = ctypes.create_string_buffer(64)
        try:
            self._resolve(ID_GET_ERROR_MESSAGE)(code, buf)
        except NvapiError:
            return "status {}".format(code)
        text = buf.value
        return text.decode("latin-1", "replace") if text else "status {}".format(code)

    def _check(self, rc, what):
        if rc != NVAPI_OK:
            raise NvapiError("{} failed: {}".format(what, self.error_text(rc)),
                             rc)

    # -- DRS session helpers -----------------------------------------------

    @staticmethod
    def _session_enter():
        fn = _NVAPI.get_instance()._resolve(ID_DRS_CREATE_SESSION)
        handle = c_void_p()
        rc = fn(byref(handle))
        _NVAPI.get_instance()._check(rc, "DRS_CreateSession")
        return handle

    @staticmethod
    def _session_exit(handle):
        try:
            fn = _NVAPI.get_instance()._resolve(ID_DRS_DESTROY_SESSION)
            fn(handle)
        except NvapiError:
            pass

    @staticmethod
    def _load(handle):
        fn = _NVAPI.get_instance()._resolve(ID_DRS_LOAD_SETTINGS)
        _NVAPI.get_instance()._check(fn(handle), "DRS_LoadSettings")

    @staticmethod
    def _save(handle):
        fn = _NVAPI.get_instance()._resolve(ID_DRS_SAVE_SETTINGS)
        rc = fn(handle)
        if rc != NVAPI_OK:
            raise NvapiError(
                "DRS_SaveSettings failed: {} (the overlay toggle needs an "
                "elevated process - one UAC prompt)".format(
                    _NVAPI.get_instance().error_text(rc)), rc)

    @staticmethod
    def get_instance():
        if _NVAPI._instance is None:
            _NVAPI._instance = _NVAPI()
        return _NVAPI._instance


def _session():
    """Context manager for a loaded DRS session."""
    import contextlib

    @contextlib.contextmanager
    def _cm():
        handle = _NVAPI._session_enter()
        try:
            _NVAPI._load(handle)
            yield handle
        finally:
            _NVAPI._session_exit(handle)

    return _cm()


# --------------------------------------------------------------------------
# DRS operations
# --------------------------------------------------------------------------

def _find_profile(handle, name):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_FIND_PROFILE_BY_NAME)
    buf = (c_uint16 * NVAPI_UNICODE_STRING_MAX)()
    _set_wstr(buf, name)
    prof = c_void_p()
    rc = fn(handle, buf, byref(prof))
    if rc == NVAPI_PROFILE_NOT_FOUND:
        return None
    _NVAPI.get_instance()._check(rc, "DRS_FindProfileByName")
    return prof


def _create_profile(handle, name):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_CREATE_PROFILE)
    prof = NVDRS_PROFILE()
    prof.version = NVDRS_PROFILE_VER
    _set_wstr(prof.profileName, name)
    out = c_void_p()
    rc = fn(handle, byref(prof), byref(out))
    if rc == NVAPI_PROFILE_NAME_IN_USE:
        return _find_profile(handle, name)
    _NVAPI.get_instance()._check(rc, "DRS_CreateProfile")
    return out


def _ensure_profile(handle, name):
    prof = _find_profile(handle, name)
    if prof is None:
        prof = _create_profile(handle, name)
    return prof


def _app_present(handle, profile, exe_path):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_FIND_APPLICATION_BY_NAME)
    buf = (c_uint16 * NVAPI_UNICODE_STRING_MAX)()
    _set_wstr(buf, exe_path)
    app = NVDRS_APPLICATION()
    app.version = NVDRS_APPLICATION_VER  # __inout: version must be valid
    found = c_void_p()
    rc = fn(handle, buf, byref(found), byref(app))
    if rc == NVAPI_OK:
        return found.value == profile.value
    if rc in (NVAPI_EXECUTABLE_NOT_FOUND, NVAPI_EXECUTABLE_PATH_IS_AMBIGUOUS):
        return False
    _NVAPI.get_instance()._check(rc, "DRS_FindApplicationByName")
    return False


def _add_app(handle, profile, exe_path):
    if _app_present(handle, profile, exe_path):
        return
    fn = _NVAPI.get_instance()._resolve(ID_DRS_CREATE_APPLICATION)
    app = NVDRS_APPLICATION()
    app.version = NVDRS_APPLICATION_VER
    _set_wstr(app.appName, exe_path)
    _set_wstr(app.userFriendlyName, os.path.splitext(os.path.basename(exe_path))[0])
    rc = fn(handle, profile, byref(app))
    if rc == NVAPI_EXECUTABLE_ALREADY_IN_USE:
        raise NvapiError(
            "DRS_CreateApplication: executable already bound to another "
            "DRS profile; overlay suppression cannot apply", rc)
    _NVAPI.get_instance()._check(rc, "DRS_CreateApplication")


def _del_app(handle, profile, exe_path):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_DELETE_APPLICATION)
    for variant in (exe_path, exe_path.replace("\\", "/")):
        buf = (c_uint16 * NVAPI_UNICODE_STRING_MAX)()
        _set_wstr(buf, variant)
        rc = fn(handle, profile, buf)
        if rc == NVAPI_OK:
            return
        if rc in (NVAPI_EXECUTABLE_NOT_FOUND,
                  NVAPI_EXECUTABLE_PATH_IS_AMBIGUOUS):
            continue  # NVAPI normalizes stored paths; try the other form
        _NVAPI.get_instance()._check(rc, "DRS_DeleteApplication")
    # Both variants missing - nothing to delete.
    return


def _set_setting(handle, profile, setting_id, value):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_SET_SETTING)
    s = NVDRS_SETTING()
    s.version = NVDRS_SETTING_VER
    s.settingId = setting_id
    s.settingType = NVDRS_DWORD_TYPE
    s.settingLocation = NVDRS_CURRENT_PROFILE_LOCATION
    s.current.u32 = value
    _NVAPI.get_instance()._check(fn(handle, profile, byref(s)),
                                 "DRS_SetSetting")


def _get_setting(handle, profile, setting_id):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_GET_SETTING)
    s = NVDRS_SETTING()
    s.version = NVDRS_SETTING_VER
    s.settingId = setting_id
    s.settingType = NVDRS_DWORD_TYPE
    rc = fn(handle, profile, setting_id, byref(s))
    if rc == NVAPI_SETTING_NOT_FOUND:
        return None
    _NVAPI.get_instance()._check(rc, "DRS_GetSetting")
    return s.current.u32


def _del_setting(handle, profile, setting_id):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_DELETE_PROFILE_SETTING)
    rc = fn(handle, profile, setting_id)
    if rc in (NVAPI_OK, NVAPI_SETTING_NOT_FOUND):
        return
    _NVAPI.get_instance()._check(rc, "DRS_DeleteProfileSetting")


def _del_profile(handle, profile):
    fn = _NVAPI.get_instance()._resolve(ID_DRS_DELETE_PROFILE)
    rc = fn(handle, profile)
    if rc not in (NVAPI_OK, NVAPI_PROFILE_NOT_FOUND):
        _NVAPI.get_instance()._check(rc, "DRS_DeleteProfile")


# --------------------------------------------------------------------------
# Public API
# --------------------------------------------------------------------------

def _suppressed_exes():
    """Executable paths the NVIDIA App overlay is suppressed for. KadalPlayer
    ships two playback backends, so both get the DRS profile entry. Exes not
    present on disk are skipped; a backend built later is picked up by the
    next startup check."""
    return [str(p) for p in (paths.mpv_exe(), paths.native_probe())
            if p.exists()]


def overlay_state():
    """Return 'disabled' when the overlay-suppression profile covers every
    shipped backend exe with the disable flag set, else 'default'."""
    api = _NVAPI.get_instance()
    api.initialize()
    exes = _suppressed_exes()
    if not exes:
        # No shipped backend exe on disk -> nothing to suppress; never 'disabled'.
        return "default"
    with _session() as handle:
        prof = _find_profile(handle, PROFILE_NAME)
        if prof is None or prof.value is None:
            return "default"
        for exe in exes:
            if not _app_present(handle, prof, exe):
                return "default"
        value = _get_setting(handle, prof, SETTING_OVERLAY_FLAGS)
        if value is not None and (value & OVERLAY_FLAGS_DISABLE_STATS):
            return "disabled"
        return "default"


def set_overlay_state(enabled):
    """Suppress (enabled=False) or restore (enabled=True) the NVIDIA overlay
    for every shipped backend exe. Returns the new state ('disabled'/'default').

    Writing the driver profile requires an elevated process; callers without
    admin rights get an NvapiError from DRS_SaveSettings.
    """
    api = _NVAPI.get_instance()
    api.initialize()
    with _session() as handle:
        prof = _ensure_profile(handle, PROFILE_NAME)
        if not enabled:
            for exe in _suppressed_exes():
                _add_app(handle, prof, exe)
            _set_setting(handle, prof, SETTING_OVERLAY_FLAGS,
                         OVERLAY_FLAGS_DISABLE_STATS)
        else:
            _del_setting(handle, prof, SETTING_OVERLAY_FLAGS)
            for exe in _suppressed_exes():
                _del_app(handle, prof, exe)
            # Tidy up: remove the profile once it is empty again.
            info = NVDRS_PROFILE()
            info.version = NVDRS_PROFILE_VER
            fn = api._resolve(ID_DRS_GET_PROFILE_INFO)
            rc = fn(handle, prof, byref(info))
            if rc == NVAPI_OK and info.numOfApps == 0 \
                    and info.numOfSettings == 0:
                _del_profile(handle, prof)
        api._save(handle)
    return overlay_state()


def overlay_cli(argv=None):
    """CLI entrypoint for toggling NVIDIA overlay suppression (--off/--on/--status [--out file])."""
    import argparse
    import json
    from pathlib import Path

    ap = argparse.ArgumentParser(description="Toggle NVIDIA overlay suppression for KadalPlayer")
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("--off", action="store_true")
    group.add_argument("--on", action="store_true")
    group.add_argument("--status", action="store_true")
    ap.add_argument("--out", metavar="result.json")
    args = ap.parse_args(argv)

    result = {"ok": False, "state": "unknown", "message": ""}
    try:
        if args.status:
            state = overlay_state()
            result.update({"ok": True, "state": state,
                           "message": "overlay state for KadalPlayer: {}".format(state)})
        else:
            if not bool(ctypes.windll.shell32.IsUserAnAdmin()):
                raise NvapiError(
                    "this operation needs an elevated process (one UAC "
                    "prompt); run the toggle from the Kadal Player GUI")
            state = set_overlay_state(enabled=not args.off)
            result.update({
                "ok": True,
                "state": state,
                "message": ("NVIDIA overlay disabled for KadalPlayer." if state == "disabled"
                            else "NVIDIA overlay re-enabled for KadalPlayer (driver default)."),
            })
    except Exception as exc:
        result.update({"ok": False, "message": str(exc)})

    if args.out:
        Path(args.out).write_text(json.dumps(result, indent=2), encoding="utf-8")
    else:
        print(json.dumps(result, indent=2))
        if not result["ok"]:
            return 1
    return 0
