"""Reversible Steam Frame backlight control. One worker owns the runtime journal."""

import math
import os
from pathlib import Path
import sys
from curve import MIN_SCALE


BRIGHTNESS = Path("/sys/class/backlight/ae94000.dsi.0/brightness")
MAXIMUM = 459
MINIMUM = 81


def _floor(base):
    # A user setting below the floor must never be raised.
    return min(base, max(MINIMUM, round(base * MIN_SCALE)))


class Backlight:
    def __init__(self, brightness=BRIGHTNESS, journal=None):
        self.brightness = Path(brightness)
        if journal is None:
            runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
            journal = Path(runtime) / "frame-adaptive-contrast.backlight"
        self.journal = Path(journal)
        self.awake = False
        self.base = None
        self._owned = ()
        try:
            base, old, new = map(int, self.journal.read_bytes().split())
        except (FileNotFoundError, ValueError):
            return
        if MINIMUM < base <= MAXIMUM and _floor(base) <= min(old, new) <= max(old, new) <= base:
            self.base, self._owned = base, (old, new)

    def _record(self, old, new):
        # A crash during a sysfs write can leave either value in the driver.
        tmp = self.journal.with_suffix(".pending")
        tmp.write_bytes(f"{self.base} {old} {new}\n".encode("ascii"))
        tmp.replace(self.journal)
        self._owned = (old, new)

    def _adopt(self, value):
        if self._owned:
            self.journal.unlink(missing_ok=True)
        self.base, self._owned = value or None, ()
        return 1.0

    def _read(self):
        self.awake = False
        try:
            maximum = int(self.brightness.with_name("max_brightness").read_bytes())
            value = int(self.brightness.read_bytes())
        except ValueError as exc:
            raise OSError("Invalid backlight reading") from exc
        if maximum != MAXIMUM or not 0 <= value <= maximum:
            raise OSError("Unsupported backlight range")
        self.awake = value > 0
        return value

    def update(self, target_scale: float) -> float:
        """Return the measured fraction for shader compensation at 12–16 Hz."""
        if not math.isfinite(target_scale):
            return self.restore()
        return self._apply(max(MIN_SCALE, min(1.0, target_scale)), immediate=False)

    def restore(self) -> float:
        """Release any remaining adjustment, including after a worker crash."""
        return self._apply(1.0, immediate=True)

    def observe(self):
        """Check standby and external changes even between fresh histograms."""
        current = self._read()
        if not current:
            self._adopt(0)
        elif self.base is None:
            self.base = current
        elif current not in (self._owned or (self.base,)):
            self._adopt(current)
        return current

    def _apply(self, scale, immediate):
        base = self.base
        current = self.observe()
        if not current or (base is not None and base != self.base):
            return 1.0

        goal = max(_floor(self.base), round(self.base * scale))
        if not immediate:
            fall, rise = round(0.035 * self.base), round(0.08 * self.base)
            goal = min(current + rise, max(current - fall, goal))
        if goal == current:
            if self._owned and current == self.base:
                return self._adopt(current)
            if self._owned and self._owned != (current, current):
                self._record(current, current)  # recovered an interrupted write
            return current / self.base

        if goal != self.base:
            self._record(current, goal)
        # The display may have slept or changed while the journal was updated.
        # sysfs has no atomic compare-and-set. Recheck just before writing.
        observed = self._read()
        if observed != current:
            return self._adopt(observed)
        self.brightness.write_bytes(f"{goal}\n".encode("ascii"))
        observed = self._read()
        if observed == current:
            raise OSError("Backlight change did not take effect")
        if observed != goal or observed == self.base:
            return self._adopt(observed)
        self._record(observed, observed)
        return observed / self.base


if __name__ == "__main__":
    if sys.argv[1:] != ["--restore"]:
        raise SystemExit("usage: backlight.py --restore")
    Backlight().restore()
