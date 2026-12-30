"""Exercise the controls and actual packaged pixels without starting SteamVR."""
from io import BytesIO
from math import cos, radians, sin
from PIL import Image
from pathlib import Path
import os
import re
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import MagicMock, patch
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import dashboard as ui
import settings
import vr

SLIDER_Y = ui.SLIDER[1] + ui.SLIDER[3] // 2


def track(value):
    left, right = ui.TRACK
    return left + (right-left)*value/100


class Controls(unittest.TestCase):
    def setUp(self):
        self.pointer = ui.Pointer()

    def click(self, key, model=ui.EXAMPLE):
        x, y, w, h = ui.CONTROLS[key]
        self.assertIsNone(self.pointer.event("down", x+w/2, y+h/2, model))
        return self.pointer.event("up", x+w/2, y+h/2, model)

    def test_toggle_preserves_strength_and_preconfiguration(self):
        off = ui.EXAMPLE._replace(enabled=False, strength=75)
        self.assertEqual(self.click("minus", off), (False, 70))
        self.assertEqual(self.click("plus", off), (False, 80))
        self.assertEqual(self.click("toggle", off), (True, 75))
        self.assertEqual(self.click("toggle"), (False, 50))
        self.assertEqual(self.click("reset", off), (False, 50))
        self.assertIsNone(self.click("reset"))
        self.assertIsNone(self.click("minus", off._replace(strength=0)))
        self.assertIsNone(self.click("plus", off._replace(strength=100)))

    def test_meters_are_passive_and_toggle_requires_a_complete_click(self):
        self.assertEqual(set(ui.CONTROLS), {"toggle", "slider", "minus", "plus", "reset", "ru", "en"})
        for x, y, w, h in ui.METERS.values():
            self.assertIsNone(ui.hit(x+w/2, y+h/2))
        self.pointer.event("down", 900, 170, ui.EXAMPLE)
        self.assertIsNone(self.pointer.event("up", track(50), SLIDER_Y, ui.EXAMPLE))
        self.pointer.event("down", 900, 170, ui.EXAMPLE)
        self.pointer.event("leave", 0, 0, ui.EXAMPLE)
        self.assertIsNone(self.pointer.event("up", 900, 170, ui.EXAMPLE))

    def test_language_buttons_require_release_on_same_target(self):
        self.assertEqual(self.click("en"), "en")
        self.assertEqual(self.click("ru"), "ru")
        self.pointer.event("down", 640, 50, ui.EXAMPLE)
        self.assertIsNone(self.pointer.event("up", 710, 50, ui.EXAMPLE))
        self.pointer.event("down", 710, 50, ui.EXAMPLE)
        self.pointer.event("hidden", 0, 0, ui.EXAMPLE)
        self.assertIsNone(self.pointer.event("up", 710, 50, ui.EXAMPLE))

    def test_language_persistence_is_independent_of_effect(self):
        with TemporaryDirectory() as tmp, patch.object(settings, "CONFIG", Path(tmp)/"settings.json"), \
                patch.object(settings, "LANGUAGE", Path(tmp)/"language"):
            self.assertEqual(settings.read_language(), "ru")
            settings.write_config(True, 60)
            before = settings.CONFIG.read_bytes()
            settings.write_language("en")
            self.assertEqual(settings.read_language(), "en")
            self.assertEqual(settings.CONFIG.read_bytes(), before)
            with self.assertRaises(ValueError):
                settings.write_language("fr")
            settings.write_config(False, 80)
            self.assertEqual(settings.read_language(), "en")
            settings.write_language("ru")
            self.assertEqual(settings.read_language(), "ru")
            settings.LANGUAGE.write_bytes(b'["en"]')
            self.assertEqual(settings.read_language(), "ru")
            settings.LANGUAGE.write_bytes(b'\xff')
            self.assertEqual(settings.read_language(), "ru")

    def test_preview_commit_and_cancel(self):
        event = lambda kind, x, y=SLIDER_Y: self.pointer.event(kind, x, y, ui.EXAMPLE)
        self.assertIsNone(event("down", track(50)))
        self.assertIsNone(event("move", track(76)))
        self.assertEqual(self.pointer.preview, 75)
        self.assertEqual(event("up", track(76)), (True, 75))
        self.assertIsNone(event("up", track(76)))
        for cancel in ("leave", "hidden"):
            event("down", track(0))
            self.assertEqual(self.pointer.preview, 0)
            event(cancel, 0)
            self.assertIsNone(event("up", track(100)))
            self.assertIsNone(self.pointer.preview)
        event("down", track(80))
        self.assertIsNone(event("up", track(80), 200))
        event("down", 100)
        self.assertIsNone(event("up", 920))
        for x, target in ((track(0)-15, 0), (track(64), 65), (track(100)+15, 100)):
            event("down", x)
            self.assertEqual(event("up", x), (True, target))
        for value in range(0, 101, ui.STEP):
            x = track(value)
            self.assertEqual(ui.hit(x, SLIDER_Y), "slider")
            event("down", x)
            self.assertEqual(self.pointer.preview, value)
            self.assertEqual(event("up", x), None if value == 50 else (True, value))

    def test_reports_distinguish_requested_and_running(self):
        config = dict(enabled=True, strength=50)
        status = dict(mode="active", scene=.11, scale=.86, hz=90)
        self.assertEqual(ui.view(config, status), ui.EXAMPLE)
        self.assertEqual(ui.view(dict(config, profile="hybrid"), status), ui.EXAMPLE)
        self.assertEqual(ui.view(config, dict(status, scale=.238327)).scale, 24)
        self.assertEqual(ui.view(config, dict(status, scale=.23)).scale, 23)
        warming = ui.view(config, dict(status, mode="warming"))
        self.assertEqual(warming, ui.View(True, 50, "warming", None, None, 90))
        self.assertEqual(ui.view(config, {}), ui.View(True, 50, "offline", None, None, 0))
        self.assertEqual(ui.view(config, dict(status, mode="off")).mode, "pending")
        self.assertEqual(ui.view(dict(config, enabled=False), status).mode, "pending")
        self.assertEqual(ui.view(dict(config, strength=0), status).mode, "zero")
        self.assertEqual(ui.view(config, status, failed=True).mode, "save_error")
        self.assertEqual(ui.view(config, dict(status, mode="../../other")).mode, "error")
        self.assertIsNone(ui.view(config, dict(status, scene=float("nan"))).scene)

    def test_backlight_codes(self):
        config = dict(enabled=True, strength=60)
        status = dict(mode="active", scene=.05, scale=268/338, base=338, hz=120)
        self.assertEqual(ui.view(config, status), ui.SHOWCASE)
        for base in (None, "338", -1, 0, 460, True, 338.0):
            self.assertEqual(ui.view(config, dict(status, base=base))[-2:], (None, None))
        for mode in ("error", "pending", "warming", "offline"):
            self.assertEqual(ui.view(config, dict(status, mode=mode))[-2:], (None, None))
        for scale in (None, "1", 1.1, float("nan")):
            self.assertEqual(ui.view(config, dict(status, scale=scale))[-2:], (None, None))

    def test_overlay_identity_and_bindings(self):
        self.assertEqual((vr._KEY, vr._TITLE), (b"frame.adaptive.contrast", b"FrameOBlack"))
        header = Path(os.environ.get("OPENVR_SDK", ROOT / ".deps/openvr")) / "headers/openvr_capi.h"
        if header.exists():
            source = header.read_text(encoding="utf-8")
            for name, slots in (("IVROverlay", vr._OVERLAY), ("IVRSystem", vr._SYSTEM)):
                table = source.split(f"struct VR_{name}_FnTable", 1)[1].split("};", 1)[0]
                names = re.findall(r"OPENVR_FNTABLE_CALLTYPE \*(\w+)\)", table)
                for fn, (index, *_) in slots.items():
                    self.assertEqual(names[index], fn)


class Artwork(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        from build_ui import add_ui
        cls.data = BytesIO()
        with ZipFile(cls.data, "w") as archive:
            add_ui(archive)

    def test_all_slider_positions_and_states(self):
        with ZipFile(self.data) as archive:
            renderer = ui.Renderer(archive)
            self.assertEqual(len(renderer.tile("icon")), 80*80*4)
            self.assertIn("native/contrast_texture.so", archive.namelist())
            keys = list(ui.CONTROLS)
            for value in range(101):
                model = ui.EXAMPLE._replace(strength=value, scene=value, scale=100-value)
                pixels = renderer.compose(model, keys[value % len(keys)])
                self.assertEqual(len(pixels), 1024*768*4)
            for language in settings.LANGUAGES:
                for mode in ui.STATES:
                    renderer.compose(ui.View(False, 0, mode, None, None, 0), "toggle", language)
                for hz in ui.REFRESH_RATES:
                    renderer.compose(ui.SHOWCASE._replace(hz=hz), language=language)
                for key in ui.CONTROLS:
                    self.assertNotEqual(renderer.compose(ui.SHOWCASE, language=language),
                                        renderer.compose(ui.SHOWCASE, key, language))
            for n in range(460):
                self.assertEqual(len(renderer.tile(f"code-{n}")), 64*52*4)
            self.assertIn("LICENSE_INTER", archive.namelist())
            with Image.open(ROOT / "icons/FrameOBlack-01-contrast-80.png") as icon:
                self.assertEqual(icon.convert("RGBA").tobytes(), renderer.tile("icon"))

    def test_language_click_updates_visible_frame_without_touching_hybrid(self):
        cfg = MagicMock()
        cfg.read_config.return_value = dict(enabled=True, strength=60)
        cfg.read_language.return_value = "ru"
        cfg.read_status.return_value = dict(mode="active", scene=.05, scale=268/338, base=338, hz=120)
        tab = MagicMock()
        tab.uses_texture = tab.visible.return_value = True
        en = [("down", 710, 50), ("up", 710, 50)]
        ru = [("down", 640, 50), ("up", 640, 50)]
        tab.events.side_effect = [[], en, en, ru, [("quit", 0, 0)]]
        with patch.dict(sys.modules, settings=cfg), patch.object(sys, "argv", [self.data]), \
                patch.object(vr, "Dashboard") as dashboard, patch.object(ui.signal, "signal"), \
                patch.object(ui.time, "sleep"), patch.object(ui.time, "monotonic", return_value=1):
            dashboard.return_value.__enter__.return_value = tab
            ui.main()
        cfg.write_config.assert_not_called()
        self.assertEqual([x.args[0] for x in cfg.write_language.call_args_list], ["en", "ru"])
        self.assertEqual(tab.upload.call_count, 3)
        frames = [c.args[0] for c in tab.upload.call_args_list]
        with ZipFile(self.data) as archive:
            renderer = ui.Renderer(archive)
            self.assertTrue(frames[0] == frames[2] == renderer.compose(ui.SHOWCASE))
            self.assertTrue(frames[1] == renderer.compose(ui.SHOWCASE, language="en"))
            self.assertTrue(frames[0] != frames[1])

    def test_gauge_fill_and_slider_positions(self):
        with ZipFile(self.data) as archive:
            renderer = ui.Renderer(archive)
            gx, gy, _, _ = ui.METERS["scale"]
            for value in range(0, 101, 5):
                pixels = renderer.compose(ui.SHOWCASE._replace(scale=value, strength=value))
                frame = Image.frombytes("RGBA", (1024, 768), bytes(pixels))
                self.assertEqual(frame.getpixel((round(track(value)), SLIDER_Y)), (255,)*4)
                for pos in range(0, 101, 5):
                    a = radians(135 + 2.7 * pos)
                    x, y = round(gx + 190 + 143*cos(a)), round(gy + 178 + 143*sin(a))
                    r, g, b, _ = frame.getpixel((x, y))
                    if pos == value:
                        self.assertGreater(min(r,g,b), 240)
                    else:
                        self.assertEqual(b > 180, pos < value)

    def test_no_idle_redraw_and_drag_saves_once(self):
        settings = MagicMock()
        settings.read_language.return_value = "ru"
        config = dict(enabled=True, strength=50)
        settings.read_config.return_value = config
        settings.read_status.return_value = dict(mode="active", scene=.12, scale=.85, hz=72)
        settings.write_config.side_effect = lambda on, value: config.update(enabled=on, strength=value)
        tab = MagicMock()
        tab.uses_texture = True
        tab.visible.return_value = True
        tab.events.side_effect = [[], [], [("down", track(50), SLIDER_Y)], [("move", track(75), SLIDER_Y)],
                                  [("up", track(75), SLIDER_Y)], [], [("quit", 0, 0)]]
        with patch.dict(sys.modules, settings=settings), patch.object(sys, "argv", [self.data]), \
                patch.object(vr, "Dashboard") as dashboard, patch.object(ui.signal, "signal"), \
                patch.object(ui.time, "sleep"), patch.object(ui.time, "monotonic", return_value=1):
            dashboard.return_value.__enter__.return_value = tab
            ui.main()
        settings.write_config.assert_called_once_with(True, 75)
        self.assertEqual(tab.upload.call_count, 2)


if __name__ == "__main__":
    unittest.main()
