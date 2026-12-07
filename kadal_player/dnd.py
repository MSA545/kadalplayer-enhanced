"""Native file drag-and-drop for Tk windows on Windows (stdlib only).

Windows sends WM_DROPFILES to top-level windows that accept files. We subclass
the window procedure with ctypes to catch that message and extract the dropped
paths via shell32's DragQueryFileW.

Notes on robustness:

- Tk creates its real top-level HWND lazily, so GetAncestor(winfo_id, GA_ROOT)
  returns a different value before/after the window is mapped. We therefore
  run a light poller that keeps the hook installed on the *current* top-level
  HWND (and reinstalls it if Tk ever replaces the window procedure).
- The callback handed to `on_files` must NOT call into Tk (it runs inside the
  native WM_DROPFILES handler). The app should only queue the paths and process
  them from the normal Tk event loop.
"""

import os
from ctypes import wintypes

try:
    import ctypes

    _user32 = ctypes.windll.user32
    _shell32 = ctypes.windll.shell32
except Exception:
    _user32 = _shell32 = None

WNDPROC = ctypes.WINFUNCTYPE(
    wintypes.LPARAM, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)

WS_EX_ACCEPTFILES = 0x00000010
WM_DROPFILES = 0x0233
GWL_WNDPROC = -4
GWL_EXSTYLE = -20
GA_ROOT = 2
POLL_MS = 500


class DragDropFiles:
    """Enable dropping files onto a Tk window; calls on_files(paths)."""

    def __init__(self, root, on_files):
        self._root = root
        self._on_files = on_files
        self._proc = None
        self._hwnd = None
        self._old_proc = None
        if _user32 is None or os.name != "nt":
            return
        self._proc = WNDPROC(self._wndproc)
        self._root.bind(
            "<Destroy>",
            lambda e: self.uninstall() if e.widget is self._root else None,
            add="+",
        )
        self._sync()
        self._schedule()
    @property
    def enabled(self):
        return self._hwnd is not None and self._old_proc is not None

    def _schedule(self):
        try:
            if self._root.winfo_exists():
                self._root.after(POLL_MS, self._tick)
        except Exception:
            pass

    def _tick(self):
        try:
            if self._root.winfo_exists():
                self._sync()
        except Exception:
            return
        self._schedule()

    def _current_hwnd(self):
        _user32.GetAncestor.argtypes = [wintypes.HWND, wintypes.UINT]
        _user32.GetAncestor.restype = wintypes.HWND
        child = int(self._root.winfo_id())
        root = _user32.GetAncestor(child, GA_ROOT)
        if root and root != child and _user32.IsWindow(root):
            return root
        return None

    def _sync(self):
        try:
            hwnd = self._current_hwnd()
        except Exception:
            return
        if hwnd is None:
            return
        if hwnd != self._hwnd:
            self._install(hwnd)
            return
        ours = ctypes.cast(self._proc, ctypes.c_void_p).value
        if self._get_long(hwnd, GWL_WNDPROC) != ours:
            self._install(hwnd)

    def _set_long(self, hwnd, index, value):
        set_long = getattr(_user32, "SetWindowLongPtrW", None)
        if set_long is None:
            set_long = _user32.SetWindowLongW
        set_long.argtypes = [wintypes.HWND, ctypes.c_int, wintypes.LPARAM]
        set_long.restype = wintypes.LPARAM
        return set_long(hwnd, index, value)

    def _get_long(self, hwnd, index):
        get_long = getattr(_user32, "GetWindowLongPtrW", None)
        if get_long is None:
            get_long = _user32.GetWindowLongW
        get_long.argtypes = [wintypes.HWND, ctypes.c_int]
        get_long.restype = wintypes.LPARAM
        return get_long(hwnd, index)

    def uninstall(self):
        if _user32 is None or not self._hwnd or not self._old_proc:
            return
        hwnd, old = self._hwnd, self._old_proc
        self._hwnd = None
        self._old_proc = None
        try:
            if _user32.IsWindow(hwnd):
                ours = ctypes.cast(self._proc, ctypes.c_void_p).value
                if self._get_long(hwnd, GWL_WNDPROC) == ours:
                    self._set_long(hwnd, GWL_WNDPROC, old)
        except Exception:
            pass

    def _install(self, hwnd):
        if self._hwnd and self._hwnd != hwnd:
            self.uninstall()
        self._hwnd = hwnd
        self._old_proc = self._set_long(
            hwnd, GWL_WNDPROC, ctypes.cast(self._proc, ctypes.c_void_p).value)
        ex = self._get_long(hwnd, GWL_EXSTYLE) or 0
        self._set_long(hwnd, GWL_EXSTYLE, ex | WS_EX_ACCEPTFILES)

        _shell32.DragAcceptFiles.argtypes = [wintypes.HWND, wintypes.BOOL]
        _shell32.DragAcceptFiles.restype = None
        _shell32.DragAcceptFiles(hwnd, True)

    def _wndproc(self, hwnd, msg, wparam, lparam):
        if msg == WM_DROPFILES:
            try:
                self._handle_drop(wparam)
            finally:
                _shell32.DragFinish.argtypes = [wintypes.HANDLE]
                _shell32.DragFinish(wparam)
            return 0

        _user32.CallWindowProcW.argtypes = [
            wintypes.LPARAM, wintypes.HWND, wintypes.UINT,
            wintypes.WPARAM, wintypes.LPARAM]
        _user32.CallWindowProcW.restype = wintypes.LPARAM
        old = self._old_proc
        if not old:
            _user32.DefWindowProcW.argtypes = [
                wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
            _user32.DefWindowProcW.restype = wintypes.LPARAM
            return _user32.DefWindowProcW(hwnd, msg, wparam, lparam)
        return _user32.CallWindowProcW(old, hwnd, msg, wparam, lparam)

    def _handle_drop(self, hdrop):
        _shell32.DragQueryFileW.argtypes = [
            wintypes.HANDLE, wintypes.UINT, wintypes.LPWSTR, wintypes.UINT]
        _shell32.DragQueryFileW.restype = wintypes.UINT

        count = _shell32.DragQueryFileW(hdrop, 0xFFFFFFFF, None, 0)
        paths = []
        for i in range(count):
            length = _shell32.DragQueryFileW(hdrop, i, None, 0)
            buf = ctypes.create_unicode_buffer(length + 1)
            _shell32.DragQueryFileW(hdrop, i, buf, length + 1)
            paths.append(buf.value)
        self._on_files(paths)
