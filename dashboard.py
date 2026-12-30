"""FrameOBlack SteamVR tab. No display, shader or backlight I/O here."""
from functools import lru_cache
import signal
import sys
import time
from typing import NamedTuple
from zipfile import ZipFile


# The renderer, pointer handlers and offline artwork generator share pixel bounds.
SWITCH = (502, 124, 490, 138)
SLIDER = (604, 349, 286, 88)
BUTTONS = {"minus": (530, 358, 70, 70), "plus": (894, 358, 70, 70),
           "reset": (530, 482, 434, 82)}
LANGUAGE_BUTTONS = {"ru": (610, 18, 64, 64), "en": (678, 18, 64, 64)}
CONTROLS = dict(toggle=SWITCH, slider=SLIDER, **BUTTONS, **LANGUAGE_BUTTONS)
METERS = {"scale": (66, 210, 380, 368), "scene": (60, 668, 190, 52),
          "hz": (700, 668, 184, 52), "current": (380, 668, 64, 52),
          "base": (476, 668, 64, 52)}
STATE = (748, 18, 244, 64)
CAPTION = (155, 433, 202, 40)
STRENGTH = (835, 275, 130, 66)
TRACK = (627, 867)
STEP = 5
DEFAULT = 50
REFRESH_RATES = (72, 80, 90, 96, 108, 120, 144)
STATES = ("active", "off", "pending", "warming", "offline", "error", "save_error", "zero")


class View(NamedTuple):
    enabled: bool
    strength: int
    mode: str
    scene: int | None
    scale: int | None
    hz: int
    current: int | None = None
    base: int | None = None


EXAMPLE = View(True, DEFAULT, "active", 11, 86, 90)
SHOWCASE = View(True, 60, "active", 5, 79, 120, 268, 338)


def view(config, status, failed=False):
    def percent(key):
        x = status.get(key)
        if type(x) in (float, int) and 0 <= x <= 1:
            return round(x * 100)

    on, value = config["enabled"], config["strength"]
    hz = status.get("hz")
    mode = status.get("mode", "offline")
    if failed:
        mode = "save_error"
    elif not isinstance(mode, str) or mode not in STATES:
        mode = "error"
    elif on and not value and mode in ("off", "active", "pending", "warming"):
        mode = "zero"
    elif mode in ("active", "off", "warming") and on != (mode != "off"):
        mode = "pending"
    scene, scale = (percent("scene"), percent("scale")) if mode == "active" else (None, None)
    # Reconstruct the verified readback before rounding the gauge to whole percent.
    base = status.get("base")
    if scale is not None and type(base) is int and 0 < base <= 459:
        current = round(status["scale"] * base)
    else:
        current = base = None
    return View(on, value, mode, scene, scale, int(hz) if hz in REFRESH_RATES else 0,
                current, base)


def available(key, value):
    return key in LANGUAGE_BUTTONS or key in ("toggle", "slider") or (key == "minus" and value > 0) or (
        key == "plus" and value < 100) or (key == "reset" and value != DEFAULT)


def hit(x, y):
    for key, (bx, by, width, height) in CONTROLS.items():
        if bx <= x < bx + width and by <= y < by + height:
            return key


def snap(value):
    return min(100, max(0, int((value + STEP / 2) // STEP) * STEP))


class Pointer:
    """Preview a drag locally. Commit once on release and cancel on lost focus."""
    def __init__(self):
        self.over = self.pressed = self.preview = None

    def event(self, kind, x, y, model):
        if kind in ("leave", "hidden"):
            self.over = self.pressed = self.preview = None
            return
        if kind not in ("down", "up", "move"):
            return
        self.over = hit(x, y)
        value = model.strength
        if kind == "down":
            self.pressed = self.over if available(self.over, value) else None
            self.preview = None
        if self.pressed == "slider":
            left, right = TRACK
            self.preview = snap(100 * (x - left) / (right - left))
        if kind != "up":
            return
        pressed, preview = self.pressed, self.preview
        self.pressed = self.preview = None
        if pressed == "slider":
            if SLIDER[1] <= y < SLIDER[1] + SLIDER[3]:
                value = preview
        elif pressed and pressed == self.over and available(pressed, value):
            if pressed in LANGUAGE_BUTTONS:
                return pressed
            if pressed == "toggle":
                return not model.enabled, value
            if pressed == "minus":
                value = max(0, value - STEP)
            elif pressed == "plus":
                value = min(100, value + STEP)
            elif pressed == "reset":
                value = DEFAULT
        if value != model.strength:
            return model.enabled, value


class Renderer:
    """Opaque patches are rasterized on the build PC. The headset needs only Python."""
    def __init__(self, archive):
        self.tile = lru_cache(maxsize=24)(lambda name: archive.read("ui/" + name))

    def compose(self, model, hover=None, language="ru"):
        frame = bytearray(self.tile(f"{language}/base"))

        def place(name, x, y, width, height):
            patch = self.tile(name)
            stride = width * 4
            if len(patch) != stride * height:
                raise ValueError(f"Bad dashboard asset {name}")
            for i in range(height):
                off = ((y+i)*1024 + x)*4
                frame[off:off+stride] = patch[i*stride:(i+1)*stride]

        value = model.strength
        for key, rect in LANGUAGE_BUTTONS.items():
            place(f"{language}/{key}-{int(hover == key)}", *rect)
        place(f"{language}/switch-{int(model.enabled)}-{int(hover == 'toggle')}", *SWITCH)
        place(f"strength-{value}", *STRENGTH)
        place(f"slider-{snap(value)}-{int(hover == 'slider')}", *SLIDER)
        for key, rect in BUTTONS.items():
            style = ("hover" if hover == key else "ready") if available(key, value) else "disabled"
            prefix = f"{language}/" if key == "reset" else ""
            place(f"{prefix}{key}-{style}", *rect)
        place(f"{language}/state-{model.mode}", *STATE)
        for key, rect in METERS.items():
            prefix = "code" if key in ("current", "base") else key
            if key == "hz":
                prefix = f"{language}/hz"
            place(f"{prefix}-{getattr(model, key)}", *rect)
        place(f"{language}/caption", *CAPTION)
        return frame


def preview():
    with ZipFile(sys.argv[0]) as bundle:
        sys.stdout.buffer.write(Renderer(bundle).compose(SHOWCASE))


def main():
    from settings import read_config, write_config, read_status, read_language, write_language
    from vr import Dashboard

    stopping = False

    def stop(*_):
        nonlocal stopping
        stopping = True

    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    pointer = Pointer()
    language = read_language()
    last = hover = target = None
    next_read = failed_until = hover_since = 0
    with ZipFile(sys.argv[0]) as bundle, Dashboard() as tab:
        renderer = Renderer(bundle)
        tab.icon(renderer.tile("icon"))
        while not stopping:
            now = time.monotonic()
            # Always submit one complete frame. Hidden tabs drain the event
            # queue and otherwise skip both status polling and GPU work.
            events = list(tab.events())
            if any(kind == "quit" for kind, _, _ in events):
                return
            if last is not None and not tab.visible():
                pointer.event("hidden", 0, 0, model)
                target = hover = None
                next_read = 0
                time.sleep(.15)
                continue
            if last is None or now >= next_read:
                model = view(read_config(), read_status(), now < failed_until)
                next_read = now + .55
            for kind, x, y in events:
                change = pointer.event(kind, x, y, model)
                if change is not None and change != language:
                    try:
                        if isinstance(change, str):
                            write_language(change)
                            language = change
                        else:
                            write_config(*change)
                        failed_until = 0
                    except (OSError, ValueError) as exc:
                        print("FrameOBlack setting failed", exc, flush=True)
                        failed_until = now + 5
                    model = view(read_config(), read_status(), now < failed_until)
                    next_read = now + .3
            # Only persistent textures support frequent updates without flicker.
            display = model
            if tab.uses_texture and pointer.preview is not None:
                display = model._replace(strength=pointer.preview)
            elif last and not tab.uses_texture:
                display = model._replace(scene=None, scale=None, current=None, base=None)
            hovered = pointer.over if pointer.preview is None else "slider"
            if not tab.uses_texture or not available(hovered, display.strength):
                hovered = None
            if target != hovered:
                target, hover_since = hovered, now
            if now - hover_since >= .075:
                hover = target
            if last != (display, hover, language):
                tab.upload(renderer.compose(display, hover, language))
                if last is None:
                    print("FrameOBlack dashboard ready,",
                          "Vulkan" if tab.uses_texture else "raw", flush=True)
                last = display, hover, language
            time.sleep(.04)
