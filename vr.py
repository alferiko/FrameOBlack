"""Linux OpenVR dashboard bindings for the Steam Frame, SDK 2.15.6."""

import ctypes as C
from pathlib import Path
import struct
import tempfile
from contextlib import ExitStack
from types import SimpleNamespace
from zipfile import ZipFile, BadZipFile


_LIBRARY = "/opt/steamvr/bin/linuxarm64/libopenvr_api.so"
_KEY = b"frame.adaptive.contrast"
_TITLE = b"FrameOBlack"
_WIDTH, _HEIGHT = 1024, 768
_MOUSE = {300: "move", 301: "down", 302: "up"}
_OVERLAY_APP = 2
_INPUT_MOUSE = 1
_STABILIZE_CLICKS = 1 << 27


class _Event(C.Structure):
    # Linux VREvent_t has 4-byte alignment. Its 48-byte union starts at byte 12.
    _fields_ = [("kind", C.c_uint32), ("device", C.c_uint32), ("age", C.c_float),
                ("data", C.c_ubyte * 48)]


_Handle = C.c_uint64
_U32 = C.c_uint32
_Scale = C.c_float * 2
_EventPtr = C.POINTER(_Event)
_HandlePtr = C.POINTER(_Handle)

# Zero-based slots in VR_IVRSystem_FnTable and VR_IVROverlay_FnTable from
# openvr_capi.h. Each tuple contains slot, return type, then argument types.
_SYSTEM = {
    "PollNextEvent": (30, C.c_bool, _EventPtr, _U32),
    "AcknowledgeQuit_Exiting": (47, None),
}
_OVERLAY = {
    "DestroyOverlay": (3, C.c_int, _Handle),
    "SetOverlayFlag": (11, C.c_int, _Handle, C.c_int, C.c_bool),
    "SetOverlayWidthInMeters": (22, C.c_int, _Handle, C.c_float),
    "IsOverlayVisible": (45, C.c_bool, _Handle),
    "PollNextOverlayEvent": (48, C.c_bool, _Handle, _EventPtr, _U32),
    "SetOverlayInputMethod": (50, C.c_int, _Handle, C.c_int),
    "SetOverlayMouseScale": (52, C.c_int, _Handle, C.POINTER(_Scale)),
    "ClearOverlayTexture": (61, C.c_int, _Handle),
    "SetOverlayRaw": (62, C.c_int, _Handle, C.c_void_p, _U32, _U32, _U32),
    "CreateDashboardOverlay": (67, C.c_int, C.c_char_p, C.c_char_p, _HandlePtr, _HandlePtr),
    "IsDashboardVisible": (68, C.c_bool),
    "IsActiveDashboardOverlay": (69, C.c_bool, _Handle),
}


def _check(code, operation):
    if code:
        raise RuntimeError(f"OpenVR {operation} failed ({code})")


def _table(api, version, slots):
    error = C.c_int()
    table = api.VR_GetGenericInterface(b"FnTable:" + version, C.byref(error))
    _check(error.value, version.decode())
    if not table:
        raise RuntimeError(f"OpenVR missing {version.decode()}")
    functions = SimpleNamespace()
    for name, (slot, result, *args) in slots.items():
        address = table[slot]
        if not address:
            raise RuntimeError(f"OpenVR missing {name}")
        setattr(functions, name, C.CFUNCTYPE(result, *args)(address))
    return functions


def _texture_library():
    """Load the bundled ARM64 bridge only in the SteamVR process."""
    archive = getattr(__loader__, "archive", None)
    if not archive:
        return None
    try:
        # A private directory on the same filesystem as the installed app.
        # Linux keeps the mapping alive after the temporary file is unlinked.
        with ZipFile(archive) as bundle, tempfile.TemporaryDirectory(
                dir=Path(archive).parent, prefix=".ac-texture-") as work:
            path = Path(work) / "contrast_texture.so"
            path.write_bytes(bundle.read("native/contrast_texture.so"))
            lib = C.CDLL(str(path))
        # The reused bridge's C symbols are local to this process. It owns
        # no overlay or settings and receives our dashboard handle per upload.
        lib.vcom_texture_new.argtypes = []
        lib.vcom_texture_new.restype = C.c_void_p
        lib.vcom_texture_submit.argtypes = [C.c_void_p, _Handle, C.c_void_p, C.c_size_t]
        lib.vcom_texture_submit.restype = C.c_int
        lib.vcom_texture_delete.argtypes = [C.c_void_p]
        lib.vcom_texture_delete.restype = None
        return lib
    except (OSError, KeyError, BadZipFile, AttributeError) as exc:
        print("FrameOBlack texture unavailable, using raw overlay", exc, flush=True)
        return None


class Dashboard:
    """Own one OpenVR session and its dashboard tab. Never force it visible."""

    def __init__(self):
        self._used = self._active = self._quitting = False
        self._cleanup = ExitStack()
        self._lib = self._texture = None
        self.uses_texture = False

    def __enter__(self):
        if self._used:
            raise RuntimeError("Dashboard instances are single-use")
        self._used = True
        api = self._api = C.CDLL(_LIBRARY)
        api.VR_InitInternal2.argtypes = [C.POINTER(C.c_int), C.c_int, C.c_char_p]
        api.VR_InitInternal2.restype = _U32
        api.VR_ShutdownInternal.argtypes = []
        api.VR_ShutdownInternal.restype = None
        api.VR_GetGenericInterface.argtypes = [C.c_char_p, C.POINTER(C.c_int)]
        api.VR_GetGenericInterface.restype = C.POINTER(C.c_void_p)

        try:
            error = C.c_int()
            # Clean up in reverse order. OpenVR borrows the VkImage and the
            # device until the overlay is detached and VR_Shutdown returns.
            self._cleanup.callback(self._release_texture)
            api.VR_InitInternal2(C.byref(error), _OVERLAY_APP, None)
            self._cleanup.callback(api.VR_ShutdownInternal)
            _check(error.value, "VR_InitInternal2")
            self._system = _table(api, b"IVRSystem_026", _SYSTEM)
            overlay = self._overlay = _table(api, b"IVROverlay_028", _OVERLAY)
            main, icon = _Handle(), _Handle()
            _check(overlay.CreateDashboardOverlay(_KEY, _TITLE,
                                                 C.byref(main), C.byref(icon)),
                   "CreateDashboardOverlay")
            self._main, self._icon = main.value, icon.value
            # SteamVR owns the thumbnail (VROverlayError_ThumbnailCantBeDestroyed).
            if self._main:
                self._cleanup.callback(overlay.DestroyOverlay, self._main)
            if not self._main or not self._icon:
                raise RuntimeError("OpenVR returned an invalid dashboard handle")
            _check(overlay.SetOverlayWidthInMeters(self._main, 1.8), "SetOverlayWidthInMeters")
            _check(overlay.SetOverlayInputMethod(self._main, _INPUT_MOUSE), "SetOverlayInputMethod")
            scale = _Scale(_WIDTH, _HEIGHT)
            _check(overlay.SetOverlayMouseScale(self._main, C.byref(scale)), "SetOverlayMouseScale")
            _check(overlay.SetOverlayFlag(self._main, _STABILIZE_CLICKS, True), "SetOverlayFlag")
            self._lib = _texture_library()
            if self._lib:
                self._texture = self._lib.vcom_texture_new()
                if self._texture:
                    self._cleanup.callback(overlay.ClearOverlayTexture, self._main)
            self._active = True
            return self
        except BaseException:
            self._cleanup.close()
            raise

    def __exit__(self, *exc):
        self._active = False
        self._cleanup.close()

    def _release_texture(self):
        if self._texture:
            self._lib.vcom_texture_delete(self._texture)
            self._texture = None
        self.uses_texture = False

    def _present(self, pixels, length):
        result = self._lib.vcom_texture_submit(self._texture, self._main, pixels, length)
        if result < 0:
            raise RuntimeError(f"OpenVR texture submission failed ({result})")
        self.uses_texture = bool(result)

    def _send(self, rgba, thumbnail):
        if not self._active or self._quitting:
            raise RuntimeError("Dashboard is not active")
        handle, width, height = (self._icon, 80, 80) if thumbnail else (self._main, _WIDTH, _HEIGHT)
        if not isinstance(rgba, (bytes, bytearray)) or len(rgba) != width * height * 4:
            raise ValueError(f"Expected {width}x{height} RGBA bytes")
        pixels = (C.c_ubyte * len(rgba)).from_buffer(rgba) if isinstance(rgba, bytearray) else rgba
        if not thumbnail and self._texture:
            self._present(pixels, len(rgba))
            return
        _check(self._overlay.SetOverlayRaw(handle, pixels, width, height, 4),
               "SetOverlayRaw (icon)" if thumbnail else "SetOverlayRaw (dashboard)")

    def upload(self, rgba: bytes | bytearray):
        self._send(rgba, False)

    def icon(self, rgba: bytes | bytearray):
        self._send(rgba, True)

    def visible(self):
        if not self._active:
            return False
        overlay = self._overlay
        return overlay.IsOverlayVisible(self._main) or (
            overlay.IsDashboardVisible() and overlay.IsActiveDashboardOverlay(self._main))

    def events(self):
        """Drain system, tab and thumbnail queues, returning top-left pixel coordinates."""
        if not self._active:
            raise RuntimeError("Dashboard is not active")
        event = _Event()
        args = C.byref(event), C.sizeof(event)
        for handle in (None, self._main, self._icon):
            while self._active and not self._quitting:
                available = (self._system.PollNextEvent(*args) if handle is None else
                             self._overlay.PollNextOverlayEvent(handle, *args))
                if not available:
                    break
                kind = event.kind
                if kind == 700:  # VREvent_Quit, not another app's ProcessQuit.
                    self._quitting = True
                    self._system.AcknowledgeQuit_Exiting()
                    yield "quit", 0, 0
                    return
                if handle is None:
                    continue
                if kind == 517:
                    target = "icon" if handle == self._icon else "dashboard"
                    raise RuntimeError(f"OpenVR ImageFailed ({target})")
                if kind == 508:
                    yield ("icon_loaded" if handle == self._icon else "loaded"), 0, 0
                elif handle == self._main:
                    if kind in _MOUSE:
                        x, y = struct.unpack_from("=ff", event.data)
                        yield _MOUSE[kind], x, _HEIGHT - y
                    elif kind == 304:
                        yield "leave", 0, 0
                    elif kind == 501:
                        yield "hidden", 0, 0
                    elif kind == 500:
                        if self.uses_texture:
                            self._present(None, 0)
                        yield "shown", 0, 0
