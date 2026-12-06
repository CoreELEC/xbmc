# SPDX-License-Identifier: GPL-2.0-or-later
"""Relative scene-light control for CoreELEC's HDR graphics white setting."""
import math
from bisect import bisect_left, bisect_right
from functools import lru_cache

DEFAULT_BOUNDS = (18, 250)
DEFAULT_IIR_WEIGHT = 50
DEFAULT_CUSTOM = (*DEFAULT_BOUNDS, 64, 240)
LOG_NINE = math.log(9)
PERCENTILES = {f'p{value}': value for value in range(1, 101)}


def choose_driver(requested, average, peak, percentile_value=None):
    """Choose one signal in reference nits before the temporal filter."""
    if requested in PERCENTILES:
        return (requested, percentile_value) if percentile_value is not None else ('average', average)
    if requested == 'blend' and peak is not None:
        if average == peak:
            return 'blend', average
        blended = math.expm1(.75 * math.log1p(average) + .25 * math.log1p(peak))
        return 'blend', min(max(average, peak), max(min(average, peak), blended))
    if requested != 'average' and peak is not None:
        return 'peak', peak
    return 'average', average


@lru_cache(maxsize=8)
def curve_logs(midpoint, saturation):
    log_midpoint = math.log(midpoint)
    log_ratio = math.log1p((saturation - midpoint) / midpoint)
    if math.isinf(log_ratio):
        log_ratio = math.log(saturation) - log_midpoint
    return log_midpoint, log_ratio


def valid_bounds(floor, ceiling):
    if type(floor) in (int, float) and type(ceiling) in (int, float) and 0 <= floor < ceiling <= 10000:
        return floor, ceiling
    return DEFAULT_BOUNDS


def custom_target_nits(scene, floor=18, ceiling=250, midpoint=64, saturation=240):
    """Map filtered scene nits to absolute graphics white, prior to PQ quantization."""
    floor, ceiling = valid_bounds(floor, ceiling)
    if (type(midpoint) not in (int, float) or type(saturation) not in (int, float)
            or not 0 < midpoint < saturation <= 10000):
        midpoint, saturation = DEFAULT_CUSTOM[2:]
    if not scene > 0:  # Includes black and NaN. The worker rejects non-finite scene readings.
        return floor
    if scene == math.inf:
        return ceiling
    log_midpoint, log_ratio = curve_logs(midpoint, saturation)
    z = (math.log(scene) - log_midpoint) * LOG_NINE / log_ratio
    # exp(-abs(z)) is bounded even for a very steep user curve.
    tail = math.exp(-abs(z))
    fraction = 1 / (1 + tail) if z >= 0 else tail / (1 + tail)
    return min(ceiling, max(floor, floor + (ceiling - floor) * fraction))


def target_nits(scene, prominence=None, custom=None, *, bounds=DEFAULT_BOUNDS, driver='p95', lift=9):
    if custom is not None:
        return custom_target_nits(scene, *custom)
    floor, ceiling = valid_bounds(*bounds)
    if prominence is None:
        prominence = 100 if driver in PERCENTILES else (15 if driver == 'peak' else 125)
    signal = scene if driver == 'peak' or driver in PERCENTILES else lift + scene
    return max(floor, min(ceiling, signal * prominence / 100))


def slider_from_nits(target):
    y = (target / 10000.0) ** (2610 / 16384)
    pq = ((3424 / 4096 + 2413 / 128 * y) / (1 + 2392 / 128 * y)) ** (2523 / 32)
    return max(0, min(100, round((100 * pq - 30) / 0.7)))


def pq_nits(code):
    x = min(1.0, max(0.0, code)) ** (32 / 2523)
    return 10000.0 * (max(0.0, x - 3424 / 4096) / (2413 / 128 - 2392 / 128 * x)) ** (16384 / 2610)


@lru_cache(maxsize=101)
def slider_nits(setting):
    return pq_nits((30.0 + .7 * setting) / 100.0)


SLIDER_NITS = tuple(slider_nits(step) for step in range(101))


@lru_cache(maxsize=32)
def allowed_steps(floor, ceiling):
    low = bisect_left(SLIDER_NITS, floor)
    high = bisect_right(SLIDER_NITS, ceiling) - 1
    if low <= high:
        return low, high
    if high < 0:
        return 0, 0
    if low >= len(SLIDER_NITS):
        return 100, 100
    # No setting falls in this interval. Minimize the distance in reference
    # nits to an endpoint; choose the lower setting on an exact tie.
    step = high if floor - SLIDER_NITS[high] <= SLIDER_NITS[low] - ceiling else low
    return step, step


def bound_slider(setting, bounds):
    low, high = allowed_steps(*bounds)
    return max(low, min(high, setting))


class Filter:
    def __init__(self):
        self.scene = None
        self.sample_time = None
        self.last_change = -math.inf
        self.target_nits = None

    def update(self, scene, now, current, prominence=None, custom=None, *, bounds=DEFAULT_BOUNDS,
               driver='p95', lift=9, low_white=False, iir_weight=DEFAULT_IIR_WEIGHT):
        if type(iir_weight) is not int or not 1 <= iir_weight <= 100:
            iir_weight = DEFAULT_IIR_WEIGHT
        if self.scene is None or iir_weight == 100:
            self.scene = scene
        else:
            history = (1.0 - iir_weight / 100.0) ** max(0.0, now - self.sample_time)
            self.scene = history * self.scene + (1.0 - history) * scene
        self.sample_time = now
        bounds = valid_bounds(*(custom[:2] if custom is not None else bounds))
        self.target_nits = target_nits(self.scene, prominence, custom, bounds=bounds, driver=driver, lift=lift)
        legal_current = bound_slider(current, bounds)
        if legal_current != current:
            self.last_change = now
            return legal_current
        target = bound_slider(slider_from_nits(self.target_nits), bounds)
        final_step = low_white and current == 1 and target == 0 and self.target_nits < SLIDER_NITS[0]
        if now - self.last_change < 2.0 or (abs(target - current) < 2 and not final_step):
            return current
        self.last_change = now
        return current + max(-4, min(4, target - current))
