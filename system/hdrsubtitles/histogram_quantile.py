# SPDX-License-Identifier: GPL-2.0-or-later
"""Bound a selected percentile in one verified 64-bin AM9 DNLP luma sample.

Returns inclusive 8-bit code bounds only. Callers supply the calibrated
histogram layout and actual histogram-window dimensions for the active route.
"""


def binned_percentile(bins, hist_pow, pixel_sum, luma_sum, width, height, *, percentile, layout_bins=None):
    """Return the unique four-code bin of the integer percentile, or None on ambiguity."""
    if type(percentile) is not int or not 1 <= percentile <= 100:
        return None
    if layout_bins != 64 or not isinstance(bins, (tuple, list)) or len(bins) != 64:
        return None
    if any(type(v) is not int for v in (hist_pow, pixel_sum, luma_sum, width, height)):
        return None
    if not 0 <= hist_pow <= 7 or not 0 < width <= 8191 or not 0 < height <= 8191:
        return None
    if not 0 < pixel_sum < (1 << 22) or not 0 <= luma_sum < (1 << 32):
        return None
    if any(type(c) is not int or not 0 <= c <= 65535 for c in bins):
        return None
    pixels = width * height
    if (pixels & ((1 << 22)-1)) != pixel_sum or pixels * 255 >= (1 << 32):
        return None
    quantum = 1 << (hist_pow + 3)
    lower = [count * quantum for count in bins]
    missing = pixels - sum(lower)
    if missing < 0 or not any(bins):
        return None
    # Hardware right-shifts each population before storing an unsigned 16-bit
    # counter. A clipped bin can absorb all otherwise unaccounted-for pixels.
    capacity = [missing if count == 65535 else min(missing, quantum-1) for count in bins]
    total_capacity = sum(capacity)
    if missing > total_capacity:
        return None
    # The known sum of 8-bit Y codes must also be feasible. This rejects mixed
    # snapshots and many domain/window mismatches without assuming a shape per bin.
    base_luma = sum(4*i*n for i, n in enumerate(lower))
    def extra_luma(order, remaining):
        contribution = 0
        for i in order:
            take = min(remaining, capacity[i])
            contribution += 4*i*take
            remaining -= take
            if not remaining:
                break
        return contribution
    minimum = base_luma + extra_luma(range(64), missing)
    maximum = base_luma + extra_luma(range(63, -1, -1), missing) + 3*pixels
    if not minimum <= luma_sum <= maximum:
        return None
    # Nearest rank is the ordered sample ceil(percentile*N/100). The upper limit before
    # and lower limit through a bin must bracket the rank for every feasible
    # distribution of dropped/clipped counts, including several clipped bins.
    rank = (percentile * pixels + 99) // 100
    before = through_capacity = 0
    for i, count in enumerate(lower):
        max_before = before + min(missing, through_capacity)
        through = before + count
        through_capacity += capacity[i]
        min_through = through + max(0, missing - (total_capacity - through_capacity))
        if max_before < rank <= min_through:
            return 4*i, 4*i+3
        before = through

    def cdf_possible(i, reached):
        # Separate additional populations on the two sides of this CDF threshold.
        # Allocate as many to the darker side as feasible for the minimum first
        # moment. Allocate as few to that side as feasible for the maximum.
        lower_left = sum(lower[:i+1])
        cap_left = sum(capacity[:i+1])
        extras_min = max(0, missing - (total_capacity - cap_left))
        extras_max = min(missing, cap_left)
        if reached:
            extras_min = max(extras_min, rank - lower_left)
        else:
            extras_max = min(extras_max, rank - 1 - lower_left)
        if extras_min > extras_max:
            return False
        low_sum = (base_luma + extra_luma(range(i+1), extras_max)
                   + extra_luma(range(i+1, 64), missing-extras_max))
        high_sum = (base_luma + 3*pixels + extra_luma(range(i, -1, -1), extras_min)
                    + extra_luma(range(63, i, -1), missing-extras_min))
        return low_sum <= luma_sum <= high_sum

    # Both predicates are monotone over the 64 ordered boundaries. Inside their
    # extrema some integer distributions may still be impossible; accepting only
    # identical endpoints is conservative even for tiny images with sparse bins.
    def boundary(guaranteed):
        left, right = 0, 63
        while left < right:
            mid = (left + right)//2
            succeeds = not cdf_possible(mid, False) if guaranteed else cdf_possible(mid, True)
            if succeeds:
                right = mid
            else:
                left = mid + 1
        return left
    first = boundary(False)
    return (4*first, 4*first+3) if first == boundary(True) else None
