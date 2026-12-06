# SPDX-License-Identifier: GPL-2.0-or-later
"""Isolated metadata parser. No video-frame capture or GPU readback."""
import json
import sys
import time
from functools import partial

import scene_metadata


def valid_nits(value):
    return type(value) in (int, float) and 0 <= value <= 10000


def metadata_percentile(metadata, peak, percentile):
    distribution = metadata.get('distribution')
    if not isinstance(distribution, (list, tuple)):
        return None
    values = [row.get('nits') for row in distribution if isinstance(row, dict) and row.get('percentage') == percentile]
    if len(values) == 1 and valid_nits(values[0]) and (peak is None or values[0] <= peak):
        return values[0]
    return None


def measure(kind, wire, include_peak=False, *, include_p80=False, include_p80_range=False,
            hardware_context=None, percentile=80, diagnostics=None, observe_histogram=None):
    if include_p80 and (type(percentile) is not int or not 1 <= percentile <= 100):
        raise ValueError('Unsupported video percentile')
    include_peak = include_peak or include_p80
    parsed = scene_metadata.parse(wire, percentile)
    source, value, peak = 'fixed fallback', None, None
    metadata = parsed.get('hdr10plus') or {}
    need_mean = kind != 'dolbyvision' and metadata.get('average_maxrgb') is None
    hardware = None
    if include_p80 or need_mean:
        if kind != 'dolbyvision' and metadata and isinstance(hardware_context, dict):
            hardware_context = dict(hardware_context, input_profile='hdr10plus')
        if observe_histogram is not None:
            hardware = observe_histogram(hardware_context, parsed, need_p80=include_p80,
                                         need_mean=need_mean, percentile=percentile)
        if diagnostics is not None:
            diagnostics['histogram_route'] = 'qualified' if hardware is not None else 'unqualified'
    if kind == 'dolbyvision':
        l1 = (parsed.get('rpu') or {}).get('l1') or {}
        if valid_nits(l1.get('avg_nits')):
            source, value = 'Dolby Vision L1', l1['avg_nits']
            if include_peak and valid_nits(l1.get('max_nits')) and l1['max_nits'] >= value:
                peak = l1['max_nits']
    else:
        average = metadata.get('average_maxrgb')
        if valid_nits(average):
            source, value = 'HDR10+ MaxRGB', average
            if include_peak:
                peak = metadata.get('peak')
                if not valid_nits(peak) or peak < average:
                    peak = None
        elif hardware is not None and valid_nits(hardware.average_nits):
            source, value = 'HDR10 histogram', hardware.average_nits
    if value is None and diagnostics is not None:
        if hardware is not None and hardware.reason:
            diagnostics['reason'] = hardware.reason
        elif kind == 'dolbyvision':
            diagnostics['reason'] = 'Dolby Vision L1 average unavailable'
        elif hardware is None:
            diagnostics['reason'] = 'HDR10 histogram calibration unavailable'
        else:
            diagnostics['reason'] = 'no valid HDR metadata or video histogram mean'
        diagnostics['side_data_bytes'] = len(wire or '')
    if include_p80:
        threshold = origin = None
        if hardware is not None and hardware.rank == percentile and valid_nits(hardware.percentile_nits):
            threshold, origin = hardware.percentile_nits, hardware.source
            if value is None and valid_nits(hardware.average_nits):
                source = 'DV video-plane histogram' if origin == 'hardware_dv_plane' else 'Video luma histogram'
                value = hardware.average_nits
        elif source == 'HDR10+ MaxRGB':
            threshold = metadata_percentile(metadata, peak, percentile)
            if threshold is not None:
                origin = 'hdr10plus_maxrgb'
        result = source, value, peak, threshold, origin
        if include_p80_range:
            return (*result, hardware.interval if hardware is not None and origin in ('hardware_luma', 'hardware_dv_plane') else None)
        return result
    if include_peak:
        return source, value, peak
    return source, value


def main():
    from amlogic_histogram import observe

    for request in sys.stdin:
        start = time.thread_time_ns()
        diagnostics = None
        extended = False
        include_p80 = False
        include_range = False
        echo_rank = False
        rank = 80
        peak = threshold = origin = interval = None
        try:
            q = json.loads(request)
            if q.get('diagnostics') is True:
                diagnostics = {}
            include_p80 = q.get('include_p80') is True
            echo_rank = include_p80 and 'percentile' in q
            rank = q.get('percentile', 80)
            include_range = include_p80 and (echo_rank or q.get('include_p80_range') is True)
            extended = q.get('include_peak') is True or include_p80
            result = measure(q['kind'], q['wire'], include_peak=extended,
                             include_p80=include_p80, include_p80_range=include_range,
                             hardware_context=q.get('hardware_context'), percentile=rank, diagnostics=diagnostics,
                             observe_histogram=partial(observe, auto_enable=q.get('auto_enable') is True))
            source, value = result[:2]
            if extended:
                peak = result[2]
            if include_p80:
                threshold, origin = result[3:5]
                if include_range:
                    interval = result[5]
        except Exception as error:
            if diagnostics is not None:
                diagnostics['reason'] = ('video histogram ioctl errno=' + str(error.errno)
                                         if isinstance(error, OSError) else 'measurement ' + type(error).__name__)
                diagnostics['side_data_bytes'] = len(request)
            source, value = 'fixed fallback', None
        reply = [source, value, (time.thread_time_ns() - start) / 1e6]
        if extended:
            reply.append(peak)
            if include_p80:
                reply.extend((threshold, origin))
                if include_range:
                    reply.append(interval)
                if echo_rank:
                    reply.append(rank if type(rank) is int and 1 <= rank <= 100 else None)
        if diagnostics is not None:
            reply = {'sample': reply, 'fallback': diagnostics if value is None else None}
        print(json.dumps(reply), flush=True)


if __name__ == '__main__':
    main()
