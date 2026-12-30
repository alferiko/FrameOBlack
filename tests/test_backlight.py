"""Use ordinary files in a temporary directory, never the hardware."""

import importlib.util
import sys
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch


sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
spec = importlib.util.spec_from_file_location(
    "backlight", Path(__file__).resolve().parents[1] / "backlight.py"
)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class BacklightTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        self.path = root / "brightness"
        self.maximum = root / "max_brightness"
        self.journal = root / "restore.txt"
        self.maximum.write_bytes(b"459\n")
        self.set_value(340)
        self.light = self.worker()

    def worker(self):
        return module.Backlight(self.path, self.journal)

    def set_value(self, value):
        self.path.write_bytes(f"{value}\n".encode())

    def value(self):
        return int(self.path.read_bytes())

    def test_idle_unchanged_and_restored_do_not_write(self):
        with patch.object(Path, "write_bytes", side_effect=AssertionError):
            self.assertEqual(self.light.update(2), 1.0)
            self.light.restore()
        self.assertTrue(self.light.awake)
        self.light.update(0.98)
        with patch.object(Path, "write_bytes", side_effect=AssertionError):
            self.assertEqual(self.light.update(0.98), self.value() / 340)
        self.light.restore()
        self.assertEqual(self.value(), 340)
        self.assertFalse(self.journal.exists())

    def test_ramp_and_limits(self):
        for base, minimum in ((459, 109), (400, 95), (340, 81), (338, 81), (202, 81),
                              (139, 81), (82, 81), (81, 81), (49, 49)):
            self.set_value(base)
            light = self.worker()
            for target, step, end in ((-1, 0.035, minimum), (1, 0.08, base)):
                for _ in range(28):
                    previous = self.value()
                    self.assertEqual(light.update(target), self.value() / base)
                    self.assertLessEqual(abs(previous - self.value()), round(step * base))
                    self.assertTrue(minimum <= self.value() <= base)
                self.assertEqual(self.value(), end)
            self.assertFalse(self.journal.exists())

    def test_sleep_wake_and_external_changes(self):
        self.light.update(0.7)
        self.set_value(0)
        with patch.object(Path, "write_bytes", side_effect=AssertionError):
            self.assertEqual(self.light.update(0.7), 1)
            self.assertFalse(self.light.awake)
            self.worker().restore()
        self.assertFalse(self.journal.exists())
        self.set_value(390)
        self.assertLess(self.light.update(0.7), 1)
        self.assertTrue(self.light.awake)
        self.set_value(250)
        self.assertEqual(self.light.update(0.7), 1)
        self.assertEqual(self.value(), 250)
        self.assertFalse(self.journal.exists())
        self.assertEqual(self.light.update(0.7), self.value() / 250)
        self.worker().restore()
        self.assertEqual(self.value(), 250)

    def test_crash_recovery_only_while_still_owned(self):
        self.light.update(0.7)
        first = self.value()
        self.light.update(0.7)
        self.set_value(first)  # user picked a previous, no longer owned setting
        self.worker().restore()
        self.assertEqual(self.value(), first)
        for state, expected in ((312, 340), (300, 340), (0, 0), (400, 400)):
            self.journal.write_bytes(b"340 312 300\n")  # interrupted write
            self.set_value(state)
            self.worker().restore()
            self.assertEqual(self.value(), expected)
            self.assertFalse(self.journal.exists())

    def test_deep_crash_recovery(self):
        for base, end in ((338, 81), (459, 109), (99, 81)):
            self.set_value(end)
            self.journal.write_text(f"{base} {end} {end}")
            self.worker().restore()
            self.assertEqual(self.value(), base)
            self.assertFalse(self.journal.exists())

    def test_all_codes_fit_transport_and_never_raise_the_base(self):
        for base in range(1, 460):
            floor = module._floor(base)
            self.assertGreaterEqual(floor, min(81, base))
            self.assertLessEqual(floor, base)
            self.assertGreaterEqual(floor / base, .235)
            self.assertEqual(floor, min(base, max(81, round(base * .238326935))))

    def test_sleep_during_write_preparation(self):
        record = self.light._record

        def sleep_after_journaling(old, new):
            record(old, new)
            self.set_value(0)

        with patch.object(self.light, "_record", sleep_after_journaling):
            self.assertEqual(self.light.update(0.65), 1)
        self.assertFalse(self.light.awake)
        self.assertEqual(self.value(), 0)
        self.assertFalse(self.journal.exists())

    def test_invalid_or_inaccessible_journal(self):
        for raw in (b"partial", b"600 340 340", b"340 1 1", b"300 340 340"):
            self.journal.write_bytes(raw)
            self.worker().restore()
            self.assertEqual(self.value(), 340)
        with patch.object(Path, "replace", side_effect=PermissionError):
            with self.assertRaises(PermissionError):
                self.light.update(0.7)
        self.assertEqual(self.value(), 340)

    def test_invalid_driver_reading_keeps_recovery_data(self):
        self.light.update(0.7)
        old = self.value()
        for maximum in (b"460\n", b"?"):
            self.maximum.write_bytes(maximum)
            with self.assertRaises(OSError):
                self.light.restore()
            self.assertEqual(self.value(), old)
            self.assertTrue(self.journal.exists())
        self.maximum.write_bytes(b"459\n")
        self.assertEqual(self.light.update(float("nan")), 1)
        self.assertEqual(self.value(), 340)


if __name__ == "__main__":
    unittest.main()
