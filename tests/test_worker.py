"""Exercise the controller against temporary backlight files and simulated frames."""
import json
import struct
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import settings
from bridge import Bridge
from backlight import Backlight
from worker import Controller


# Independent stereo fixtures in the format emitted by layer/hist.comp.
COUNT = 2 * 2892
BLACK = (0, 0)
MID_GRAY = (13, 128)
WHITE = (63, 255)


class ControllerTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        self.light = root / "brightness"
        self.light.write_text("400")
        (root / "max_brightness").write_text("459")
        self.journal = root / "journal"
        self.link = Bridge(root / "ipc")
        self.addCleanup(self.link.close)
        self.ctl = Controller(Backlight(self.light, self.journal), self.link)
        self.now = time.monotonic_ns()
        self.config = dict(enabled=True, strength=100)
        self.hz = 120

    def send(self, sample=BLACK, step=62500000):
        self.now += step
        index, code = sample
        bins = [0]*64
        bins[index] = COUNT
        codes = [0]*256
        codes[code] = COUNT
        struct.pack_into("<Q320IfIII", self.link.mem, 8, self.now-1000, *bins, *codes, 0.1, 1, 4545, 4)
        return self.ctl.tick(self.config, self.now, self.hz)

    def dim(self):
        self.assertEqual(self.send(), "pending")
        for _ in range(32):
            self.assertEqual(self.send(), "warming")
            self.assertEqual(int(self.light.read_text()), 400)
        for _ in range(90):
            self.assertEqual(self.send(), "active")
        self.assertEqual(int(self.light.read_text()), 95)
        self.assertEqual(struct.unpack_from("<H", self.link.mem)[0], 2375)

    def test_off(self):
        self.dim()
        self.config["enabled"] = False
        self.assertEqual(self.send(), "off")
        self.assertEqual(int(self.light.read_text()), 400)
        self.assertEqual(self.link.mem[:8], bytes(8))

    def test_zero(self):
        self.dim()
        self.config["strength"] = 0
        self.assertEqual(self.send(), "off")
        self.assertEqual(int(self.light.read_text()), 400)

    def test_interruption(self):
        self.dim()
        self.assertEqual(self.ctl.tick(self.config, self.now + 400000000), "pending")
        self.assertEqual(int(self.light.read_text()), 400)
        self.assertFalse(self.journal.exists())

    def test_crash(self):
        self.dim()
        Backlight(self.light, self.journal).restore()
        self.assertEqual(int(self.light.read_text()), 400)
        self.assertFalse(self.journal.exists())

    def test_display_sleeps(self):
        self.dim()
        self.light.write_text("0")
        self.assertEqual(self.send(), "pending")
        for _ in range(5):
            self.send()
        self.assertEqual(int(self.light.read_text()), 0)
        self.assertEqual(self.link.mem[:8], bytes(8))

    def test_manual_brightness(self):
        self.dim()
        self.light.write_text("301")
        self.assertEqual(self.send(), "pending")
        self.send()
        self.config["enabled"] = False
        self.send()
        self.assertEqual(int(self.light.read_text()), 301)

    def test_corrupt_histogram(self):
        self.dim()
        self.link.mem[16:272] = bytes(256)
        self.assertEqual(self.ctl.tick(self.config, self.now, self.hz), "pending")
        self.assertEqual(int(self.light.read_text()), 400)

    def test_bad_second_histogram_fails_open(self):
        self.dim()
        self.link.mem[272:1296] = bytes(1024)
        self.assertEqual(self.ctl.tick(self.config, self.now, self.hz), "pending")
        self.assertEqual(int(self.light.read_text()), 400)

    def test_wake_guard_after_sleep_and_during_warmup(self):
        self.dim()
        for ticks in (10, 20, 32):
            self.light.write_text("0")
            self.assertEqual(self.send(), "pending")
            self.assertIsNone(self.ctl.light.base)
            self.assertEqual(self.link.mem[:8], bytes(8))
            self.light.write_text("338")
            self.assertEqual(self.send(), "pending")
            for _ in range(ticks):
                self.assertEqual(self.send(), "warming")
                self.assertEqual(int(self.light.read_text()), 338)
                self.assertFalse(self.journal.exists())
                self.assertEqual(struct.unpack_from("<H", self.link.mem)[0], 10000)
        for _ in range(90):
            self.assertEqual(self.send(), "active")
        self.assertEqual(int(self.light.read_text()), 81)
        self.assertEqual(struct.unpack_from("<H", self.link.mem)[0], 2396)
        self.assertEqual(self.link.mem[2], 0)
        self.config['strength'] = 50
        for _ in range(50):
            self.send()
        self.assertEqual(int(self.light.read_text()), 209)

    def test_no_wake_dimming_on_missing_frames(self):
        self.dim()
        self.light.write_text("0")
        self.ctl.tick(self.config, self.now + 100, self.hz)
        self.assertEqual(self.link.mem[:8], bytes(8))
        self.light.write_text("338")
        self.assertEqual(self.send(), "pending")
        self.assertEqual(self.send(), "warming")
        self.assertEqual(self.send(step=2_500_000_000), "pending")
        self.assertEqual(self.send(), "warming")
        self.assertEqual(int(self.light.read_text()), 338)

    def test_manual_brightness_or_refresh_change_restarts_guard(self):
        self.dim()
        self.hz = 90
        self.assertEqual(self.send(), "pending")
        self.assertEqual(int(self.light.read_text()), 400)
        for _ in range(23):
            self.assertEqual(self.send(), "warming")
        self.light.write_text("49")
        self.assertEqual(self.send(), "pending")
        for _ in range(32):
            self.assertEqual(self.send(), "warming")
        for _ in range(90):
            self.assertEqual(self.send(), "active")
        self.assertEqual(int(self.light.read_text()), 49)
        self.assertFalse(self.journal.exists())

    def test_transport(self):
        for scale in (.237, 81/338, 209/338, 1):
            self.link.send(scale)
            command = struct.unpack_from("<Q", self.link.mem)[0]
            self.assertEqual(command & 0xffffff, round(scale*10000))
            self.assertLess(abs((command >> 24) - (time.monotonic_ns() // 1000000)), 100)
        for scale in (None, float('nan'), .234, 2):
            self.link.send(scale)
            self.assertEqual(self.link.mem[:8], bytes(8))

    def test_bright_cut(self):
        self.dim()
        for _ in range(16):
            self.send(WHITE)
        self.assertEqual(int(self.light.read_text()), 400)

    def test_mid_gray_uses_linear_scene_level(self):
        self.dim()
        self.assertEqual(self.send(MID_GRAY), "active")
        self.assertAlmostEqual(self.ctl.curve.scene, 13 / 63)
        self.assertGreater(int(self.light.read_text()), 95)

    def test_settings(self):
        with patch.object(settings, "CONFIG", self.light.parent / "config"):
            self.assertEqual(settings.read_config(), dict(enabled=False, strength=50))
            for extra in ("unused", 12, False, {"value": 1}):
                settings.CONFIG.write_text(json.dumps(dict(enabled=True, strength=73, extra=extra)))
                self.assertEqual(settings.read_config(), dict(enabled=True, strength=73))
                settings.write_config(**settings.read_config())
                self.assertNotIn("extra", json.loads(settings.CONFIG.read_text()))
            settings.write_config(True, 37)
            self.assertEqual(settings.read_config(), dict(enabled=True, strength=37))
            with self.assertRaises(ValueError):
                settings.write_config(True, 108)
            settings.CONFIG.write_text('{"enabled": "yes", "strength": true}')
            self.assertFalse(settings.read_config()["enabled"])
