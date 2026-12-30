"""Content-adaptive, shared backlight request for a pair of LCD panels."""

import math

# The highlight response groups sRGB codes 0–64 at the same minimum.
POWER = tuple((max(64, i) / 255) ** 2.4 for i in range(256))
MIN_SCALE = (2/3) * (1 + 2 * POWER[64]) / 3


def _highlight_scale(hist, total):
    """Average over the brightest 0.05–1.5%, including fractional edge bins."""
    if (hist is None or len(hist) != 256 or sum(hist) != total or
            any(n < 0 or not math.isfinite(n) for n in hist)):
        return None
    apl = sum(i*n for i, n in enumerate(hist)) * (100 / (255*total))
    upper = min(1., 2/3 + apl/75)
    low, high = .0005 * total, .015 * total
    rank = acc = 0
    for level in range(255, 63, -1):
        following = total if level == 64 else rank + hist[level]
        x = POWER[level]
        target = max(x, upper * (1 + 2*x)/3)
        acc += max(0., min(high, following) - max(low, rank)) * target
        if following >= high:
            return min(1., max(MIN_SCALE, acc / (high-low)))
        rank = following


def _smoothstep(start, end, value):
    x = min(1.0, max(0.0, (value - start) / (end - start)))
    return x * x * (3.0 - 2.0 * x)


class AdaptiveCurve:
    """Estimate a physical brightness fraction relative to the user's setting.

    Feed fresh, uncompensated samples from both eyes as two histograms of
    the brightest channel. The shader uses 64 linear bins for the scene
    average and 256 sRGB codes for the distribution of highlights.
    The shader must compensate using the actual, possibly quantised, fraction.
    """

    BINS = 64
    HIGHLIGHT_WEIGHT = 0.60
    MEAN_RANGE = (0.025, 0.32)
    HIGHLIGHT_RANGE = (0.002, 0.10)
    DARK_HOLD = 0.25
    DIM_TAU = 0.65
    BRIGHTEN_TAU = 0.075
    DEADBAND = 0.012  # < 1 percentage point of base brightness at full strength
    MAX_GAP = 0.55

    def __init__(self):
        self.reset()

    def reset(self):
        """Return to the user's brightness and forget all adaptation history."""
        self.scene = 0.0
        self.scale = 1.0
        self._target = 0.0
        self._depth = 0.0
        self._dark_time = 0.0
        return self.scale

    def update(self, pair, strength=50, dt=1 / 30):
        """Hybrid combines average scene load and the distribution of highlights."""
        if not (0 < dt <= self.MAX_GAP and 0 < strength <= 100 and pair and len(pair) == 2):
            return self.reset()
        linear, encoded = pair
        depth = self._area_depth(linear)
        highlights = _highlight_scale(encoded, sum(linear)) if depth is not None else None
        if highlights is None:
            return self.reset()
        depth += self.HIGHLIGHT_WEIGHT * ((1 - highlights) / (1 - MIN_SCALE) - depth)
        if depth > 1 - 1e-10:
            depth = 1.
        return self._adapt(depth, strength, dt)

    def _area_depth(self, hist):
        if hist is None or len(hist) != self.BINS:
            return None

        total = weighted = highlights = 0
        last = self.BINS - 1
        for i, count in enumerate(hist):
            if count < 0 or not math.isfinite(count):
                return None
            total += count
            weighted += i * count
            # Full-white equivalent area above half intensity. A few bright
            # stars should affect the estimate much less than a large window.
            if 2 * i > last:
                highlights += (2 * i - last) * count
        if not total:
            return None
        self.scene = weighted / (last * total)
        load = highlights / (last * total)
        return (1 - _smoothstep(*self.MEAN_RANGE, self.scene)) * (
            1 - _smoothstep(*self.HIGHLIGHT_RANGE, load)
        )

    def _adapt(self, depth, strength, dt):
        if depth in (0.0, 1.0) or abs(depth - self._target) >= self.DEADBAND:
            self._target = depth

        # Ignore brief fades to black. On bright cuts, promptly restore
        # highlight headroom. Integrate the part of dt beyond the hold only.
        if self._target > self._depth:
            self._dark_time += dt
            elapsed = min(dt, max(0.0, self._dark_time - self.DARK_HOLD))
            tau = self.DIM_TAU
        else:
            self._dark_time = 0.0
            elapsed = dt
            tau = self.BRIGHTEN_TAU
        self._depth += (self._target - self._depth) * -math.expm1(-elapsed / tau)
        if abs(self._target - self._depth) < 0.001:
            self._depth = self._target

        self.scale = max(MIN_SCALE, 1.0 - (1.0 - MIN_SCALE) * self._depth * (strength / 100))
        return self.scale
