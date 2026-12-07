"""Detect HDR-capable active displays on Windows (CCD API).

Primary route: DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2 (type 15),
which separates true HDR (highDynamicRangeSupported, bit 4) from wider
gamut / WCG-only displays (wideColorSupported, bit 6). Falls back to type 9
(advancedColorSupported, bit 0) on systems that do not support type 15, but
marks the result as unconfirmed.

Conservative by design: any failure (non-Windows, WDDM unavailable, access
denied, unexpected struct layout) returns an empty list, so the caller treats
HDR as unavailable rather than guessing.
"""
import ctypes
import os

QDC_ONLY_ACTIVE_PATHS = 0x00000002
QUERY_TYPE_SOURCE_NAME = 1
QUERY_TYPE_ADVANCED_COLOR_INFO = 9
QUERY_TYPE_ADVANCED_COLOR_INFO_2 = 15
# _DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 value bits
ADVANCED_COLOR_SUPPORTED_2 = 0x1
HIGH_DYNAMIC_RANGE_SUPPORTED = 0x10
HIGH_DYNAMIC_RANGE_ENABLED = 0x20
WIDE_COLOR_SUPPORTED = 0x40

# Advanced color mode values
ADVANCED_COLOR_MODE_HDR = 2

# Fallback bit for type 9 (unconfirmed; advanced color may be WCG-only)
ADVANCED_COLOR_SUPPORTED_1 = 0x1


if os.name == "nt":
    class _LUID(ctypes.Structure):
        _fields_ = [("LowPart", ctypes.c_uint), ("HighPart", ctypes.c_int)]

    class _Header(ctypes.Structure):
        _fields_ = [
            ("type", ctypes.c_uint),
            ("size", ctypes.c_uint),
            ("adapterId", _LUID),
            ("id", ctypes.c_uint),
        ]

    class _Rational(ctypes.Structure):
        _fields_ = [("Numerator", ctypes.c_uint), ("Denominator", ctypes.c_uint)]

    class _SourceInfo(ctypes.Structure):
        _fields_ = [
            ("adapterId", _LUID),
            ("id", ctypes.c_uint),
            ("modeInfoIdx", ctypes.c_uint),
            ("statusFlags", ctypes.c_uint),
        ]

    class _TargetInfo(ctypes.Structure):
        _fields_ = [
            ("adapterId", _LUID),
            ("id", ctypes.c_uint),
            ("modeInfoIdx", ctypes.c_uint),
            ("outputTechnology", ctypes.c_int),
            ("rotation", ctypes.c_uint),
            ("scaling", ctypes.c_uint),
            ("refreshRate", _Rational),
            ("scanLineOrdering", ctypes.c_uint),
            ("targetAvailable", ctypes.c_int),
            ("statusFlags", ctypes.c_uint),
        ]

    class _PathInfo(ctypes.Structure):
        _fields_ = [
            ("sourceInfo", _SourceInfo),
            ("targetInfo", _TargetInfo),
            ("flags", ctypes.c_uint),
        ]

    class _ModeInfo(ctypes.Structure):
        # Only the SIZE matters; content is ignored. layout matches the
        # documented DISPLAYCONFIG_MODE_INFO (infoType+id+adapterId+union).
        _fields_ = [
            ("infoType", ctypes.c_uint),
            ("id", ctypes.c_uint),
            ("adapterId", _LUID),
            ("_union", ctypes.c_ubyte * 48),
        ]

    class _AdvancedColorInfo(ctypes.Structure):
        _fields_ = [
            ("header", _Header),
            ("value", ctypes.c_uint),
            ("colorEncoding", ctypes.c_uint),
            ("bitsPerColorChannel", ctypes.c_uint),
        ]

    class _AdvancedColorInfo2(ctypes.Structure):
        _fields_ = [
            ("header", _Header),
            ("value", ctypes.c_uint),
            ("colorEncoding", ctypes.c_uint),
            ("bitsPerColorChannel", ctypes.c_uint),
            ("activeColorMode", ctypes.c_uint),
        ]

    class _SourceDeviceName(ctypes.Structure):
        _fields_ = [
            ("header", _Header),
            ("viewGdiDeviceName", ctypes.c_wchar * 32),
        ]

    class _Rect(ctypes.Structure):
        _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long),
                    ("right", ctypes.c_long), ("bottom", ctypes.c_long)]

    class _MonitorInfoExW(ctypes.Structure):
        _fields_ = [
            ("cbSize", ctypes.c_uint),
            ("rcMonitor", _Rect),
            ("rcWork", _Rect),
            ("dwFlags", ctypes.c_uint),
            ("szDevice", ctypes.c_wchar * 32),
        ]


def _window_monitor_device(user32, hwnd):
    if not hwnd:
        return None
    try:
        user32.MonitorFromWindow.restype = ctypes.c_void_p
        user32.MonitorFromWindow.argtypes = [ctypes.c_void_p, ctypes.c_uint]
        user32.GetMonitorInfoW.restype = ctypes.c_int
        user32.GetMonitorInfoW.argtypes = [ctypes.c_void_p, ctypes.POINTER(_MonitorInfoExW)]
        hmon = user32.MonitorFromWindow(ctypes.c_void_p(int(hwnd)), 2)  # MONITOR_DEFAULTTONEAREST
        if not hmon:
            return None
        mi = _MonitorInfoExW()
        mi.cbSize = ctypes.sizeof(mi)
        if not user32.GetMonitorInfoW(hmon, ctypes.byref(mi)):
            return None
        return mi.szDevice or None
    except Exception:
        return None


def _source_device_name(user32, source):
    info = _SourceDeviceName()
    info.header.type = QUERY_TYPE_SOURCE_NAME
    info.header.size = ctypes.sizeof(info)
    info.header.adapterId.LowPart = source.adapterId.LowPart
    info.header.adapterId.HighPart = source.adapterId.HighPart
    info.header.id = source.id
    if user32.DisplayConfigGetDeviceInfo(ctypes.byref(info.header)) != 0:
        return None
    return info.viewGdiDeviceName or None


def _assign_header(info, header_type, target):
    info.header.type = header_type
    info.header.size = ctypes.sizeof(info)
    info.header.adapterId.LowPart = target.adapterId.LowPart
    info.header.adapterId.HighPart = target.adapterId.HighPart
    info.header.id = target.id


def _query_advanced_color_2(user32, info, target):
    _assign_header(info, QUERY_TYPE_ADVANCED_COLOR_INFO_2, target)
    if user32.DisplayConfigGetDeviceInfo(ctypes.byref(info.header)) != 0:
        return None
    return {
        "advanced_color_supported": bool(info.value & ADVANCED_COLOR_SUPPORTED_2),
        "hdr_supported": bool(info.value & HIGH_DYNAMIC_RANGE_SUPPORTED),
        "hdr_user_enabled": bool(info.value & HIGH_DYNAMIC_RANGE_ENABLED),
        "wide_color_supported": bool(info.value & WIDE_COLOR_SUPPORTED),
        "bits_per_color_channel": info.bitsPerColorChannel,
        "active_color_mode": info.activeColorMode,
        "confidence": "advanced_color_2",
    }


def _query_advanced_color(user32, info, target):
    _assign_header(info, QUERY_TYPE_ADVANCED_COLOR_INFO, target)
    if user32.DisplayConfigGetDeviceInfo(ctypes.byref(info.header)) != 0:
        return None
    return {
        "advanced_color_supported": bool(info.value & ADVANCED_COLOR_SUPPORTED_1),
        # Bit 0 is broad; it does NOT confirm true HDR (may be WCG-only).
        "hdr_supported": None,
        "hdr_user_enabled": None,
        "wide_color_supported": None,
        "bits_per_color_channel": info.bitsPerColorChannel,
        "active_color_mode": None,
        "confidence": "advanced_color_1",
    }


def detect_hdr_targets(flags=QDC_ONLY_ACTIVE_PATHS, hwnd=None):
    """Return per-target HDR info for active displays (filtered to hwnd's monitor when matched).

    Each entry: {"adapter_id": str, "target_id": int,
                 "hdr_supported": bool | None,
                 "hdr_user_enabled": bool | None,
                 "wide_color_supported": bool | None,
                 "bits_per_color_channel": int,
                 "active_color_mode": int | None,
                 "confidence": str}
    """
    if os.name != "nt":
        return []
    try:
        user32 = ctypes.windll.user32
        user32.GetDisplayConfigBufferSizes.restype = ctypes.c_int
        user32.GetDisplayConfigBufferSizes.argtypes = [
            ctypes.c_uint, ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
        ]
        user32.QueryDisplayConfig.restype = ctypes.c_int
        user32.QueryDisplayConfig.argtypes = [
            ctypes.c_uint,
            ctypes.POINTER(ctypes.c_uint),
            ctypes.POINTER(_PathInfo),
            ctypes.POINTER(ctypes.c_uint),
            ctypes.POINTER(_ModeInfo),
            ctypes.c_void_p,
        ]
        user32.DisplayConfigGetDeviceInfo.restype = ctypes.c_int
        user32.DisplayConfigGetDeviceInfo.argtypes = [ctypes.POINTER(_Header)]

        paths = None
        path_count = 0
        for _ in range(2):  # retry once in case config changed between calls
            p_path = ctypes.c_uint()
            p_mode = ctypes.c_uint()
            if user32.GetDisplayConfigBufferSizes(
                    flags, ctypes.byref(p_path), ctypes.byref(p_mode)) != 0:
                return []
            path_count = p_path.value
            mode_count = max(p_mode.value, 1)
            paths = (_PathInfo * path_count)()
            modes = (_ModeInfo * mode_count)()
            pc = ctypes.c_uint(path_count)
            mc = ctypes.c_uint(mode_count)
            rc = user32.QueryDisplayConfig(
                flags, ctypes.byref(pc), paths, ctypes.byref(mc), modes, None,
            )
            if rc == 0:
                path_count = pc.value
                break
            if rc != 122:  # ERROR_INSUFFICIENT_BUFFER
                return []
            if _ == 1:
                return []

        wanted_dev = _window_monitor_device(user32, hwnd) if hwnd else None
        out = []
        for i in range(path_count):
            target = paths[i].targetInfo
            if not target.targetAvailable:
                continue
            gdi_dev = _source_device_name(user32, paths[i].sourceInfo)
            entry = {
                "adapter_id": "{:08x}-{:08x}".format(
                    target.adapterId.LowPart, target.adapterId.HighPart),
                "target_id": target.id,
                "device_name": gdi_dev,
            }
            info2 = _AdvancedColorInfo2()
            info = _query_advanced_color_2(user32, info2, target)
            if info is None:
                info = _query_advanced_color(
                    user32, _AdvancedColorInfo(), target)
            if info is None:
                continue
            entry.update(info)
            out.append(entry)
        if hwnd:
            return [e for e in out if e.get("device_name") == wanted_dev] if wanted_dev else []
        return out
    except Exception:
        return []


def hdr_active(hwnd=None):
    """True if the active display (or window's monitor) has HDR actually ON.

    Windows may advertise HDR support while leaving HDR mode off; in that case
    nothing about the content is HDR-visible and --live-hdr must not be passed.
    """
    return any(
        (t.get("active_color_mode") == ADVANCED_COLOR_MODE_HDR)
        for t in detect_hdr_targets(hwnd=hwnd)
    )
