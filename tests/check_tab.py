"""Confirm dashboard registration with OpenVR, without displaying the dashboard."""
import ctypes as C
import sys
import os

sys.path.insert(0, os.path.expanduser("~/.local/share/adaptive-contrast/adaptive-contrast.pyz"))
import vr

api = C.CDLL(vr._LIBRARY)
api.VR_InitInternal2.argtypes = [C.POINTER(C.c_int), C.c_int, C.c_char_p]
api.VR_InitInternal2.restype = C.c_uint32
api.VR_ShutdownInternal.argtypes = []
api.VR_ShutdownInternal.restype = None
api.VR_GetGenericInterface.argtypes = [C.c_char_p, C.POINTER(C.c_int)]
api.VR_GetGenericInterface.restype = C.POINTER(C.c_void_p)
error = C.c_int()
api.VR_InitInternal2(C.byref(error), 3, None)  # VRApplication_Background
vr._check(error.value, "VR_InitInternal2")
try:
    table = vr._table(api, b"IVROverlay_028", {
        "FindOverlay": (0, C.c_int, C.c_char_p, C.POINTER(C.c_uint64)),
    })
    handle = C.c_uint64()
    vr._check(table.FindOverlay(vr._KEY, C.byref(handle)), vr._KEY.decode())
    get_name = vr._table(api, b"IVROverlay_028", {
        "GetOverlayName": (5, C.c_uint32, C.c_uint64, C.c_char_p, C.c_uint32, C.POINTER(C.c_int)),
    }).GetOverlayName
    title = C.create_string_buffer(256)
    get_name(handle, title, len(title), C.byref(error))
    vr._check(error.value, "GetOverlayName")
    if not handle.value or title.value != vr._TITLE:
        raise RuntimeError(f"Unexpected dashboard handle or name: {title.value!r}")
    print(title.value.decode(), "registered")
finally:
    api.VR_ShutdownInternal()
