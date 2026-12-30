"""Exercise the Hybrid response on synthetic stereo histograms."""
import sys
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from curve import AdaptiveCurve, MIN_SCALE


COUNT = 2 * 2892  # Samples inside the two circles in layer/hist.comp.
BLACK_SCALE = 0.23832693509945674


def linear_bin(gray):
    """Map an 8-bit sRGB code to its linear bin as in layer/hist.comp."""
    code = gray / 255
    linear = code / 12.92 if code <= .04045 else ((code + .055) / 1.055) ** 2.4
    return min(63, int(linear * 64))


def scene(gray=0, white=0, size=COUNT):
    lin, srgb = [0]*64, [0]*256
    lin[linear_bin(gray)] = srgb[gray] = size - white
    lin[-1] += white
    srgb[-1] += white
    return lin, srgb


def run_for(curve, hist, seconds=6, hz=16, strength=100):
    for _ in range(round(seconds * hz)):
        curve.update(hist, strength, 1 / hz)
    return curve.scale


class CurveTests(unittest.TestCase):
    def test_srgb_histogram_boundaries(self):
        for gray, index in ((0, 0), (10, 0), (11, 0), (33, 0), (34, 1),
                            (64, 3), (128, 13), (187, 31), (188, 32), (255, 63)):
            with self.subTest(gray=gray):
                linear, encoded = scene(gray)
                self.assertEqual(linear[index], COUNT)
                self.assertEqual(encoded[gray], COUNT)
                curve = AdaptiveCurve()
                curve.update((linear, encoded))
                self.assertAlmostEqual(curve.scene, index / 63)

    def test_black_floor_and_default_strength(self):
        curve = AdaptiveCurve()
        self.assertAlmostEqual(MIN_SCALE, BLACK_SCALE, places=12)
        self.assertAlmostEqual(run_for(curve, scene()), BLACK_SCALE, places=12)
        self.assertEqual(curve.scene, 0)
        self.assertAlmostEqual(curve.update(scene()), (1+BLACK_SCALE)/2)
        self.assertEqual(curve.update(scene(), 0), 1.0)
        self.assertEqual(curve.update(scene(), 100), 1.0)

    def test_highlight_percentile_has_no_hard_jump(self):
        levels = [run_for(AdaptiveCurve(), scene(16, n)) for n in range(97)]
        self.assertEqual(levels, sorted(levels))
        self.assertLess(max(y-x for x,y in zip(levels,levels[1:])), .009)
        self.assertGreater(levels[8], BLACK_SCALE)
        self.assertLess(levels[8], .32)
        self.assertGreater(levels[96], .65)
        self.assertAlmostEqual(run_for(AdaptiveCurve(), scene(16, 16, 2*COUNT)), levels[8])

    def test_uniform_scenes_dim_monotonically(self):
        scales = [run_for(AdaptiveCurve(), scene(i)) for i in range(256)]
        self.assertEqual(scales, sorted(scales))
        self.assertAlmostEqual(scales[0], BLACK_SCALE)
        self.assertTrue(BLACK_SCALE < scales[64] < 1)
        self.assertEqual(scales[-1], 1)

    def test_strength_order_during_transitions(self):
        curves = [AdaptiveCurve() for _ in range(11)]
        for n in [0]*30 + [50]*4 + [COUNT]*6 + [25]*30:
            scales = [c.update(scene(0,n), i*10, 0.1) for i,c in enumerate(curves)]
            self.assertEqual(scales, sorted(scales, reverse=True))
            self.assertEqual(scales[0], 1.0)
            self.assertGreaterEqual(scales[-1], BLACK_SCALE)

    def test_brief_fade_and_bright_cut(self):
        curve = AdaptiveCurve()
        self.assertEqual(run_for(curve, scene(), .2, 30), 1)
        self.assertEqual(curve.update(scene(255), 100), 1)
        self.assertEqual(run_for(curve, scene(), .2, 30), 1)
        self.assertGreater(run_for(curve, scene(), .1, 30), .93)
        self.assertAlmostEqual(run_for(curve, scene()), BLACK_SCALE)
        self.assertGreater(run_for(curve, scene(255), .2, 30), .94)
        self.assertEqual(run_for(curve, scene(255), 1), 1)
        self.assertEqual(curve.scene, 1)

    def test_adaptation_time_independent_of_sample_rate(self):
        levels = [run_for(AdaptiveCurve(), scene(), 1, hz) for hz in (5,15,30,90,120)]
        self.assertLess(max(levels)-min(levels), 1e-10)
        self.assertTrue(.45 < levels[0] < .50)

    def test_highlight_noise_does_not_pump(self):
        curve = AdaptiveCurve()
        stable = run_for(curve, scene(16, 50))
        for n in (51,49,50)*20:
            self.assertEqual(curve.update(scene(16,n), 100), stable)

    def test_invalid_input_resets(self):
        curve = AdaptiveCurve()
        for pair in (None, (), ([],[]), ([1]*64,None), ([1]*64,[2]*256),
                     ([0]*64,[0]*256), ([1]*63+[-1],[1]*256),
                     ([float("nan")]*64,[0]*256), ([4]*64,[-1,3]+[1]*254)):
            self.assertLess(run_for(curve, scene(), 1), 1)
            self.assertEqual(curve.update(pair, 100, .1), 1)
        for strength, dt in ((100,.6), (100,0), (-1,.1), (101,.1)):
            self.assertLess(run_for(curve, scene(), 1), 1)
            self.assertEqual(curve.update(scene(), strength, dt), 1)
            self.assertEqual(curve.update(scene(), 100, .1), 1)
