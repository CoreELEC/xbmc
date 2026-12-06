# SPDX-License-Identifier: GPL-2.0-or-later
"""Read one AM9 DNLP snapshot and interpret it only on calibrated routes."""
import errno
import fcntl
import json
import os
import struct
import time
from functools import lru_cache
from pathlib import Path
from typing import NamedTuple

from model import pq_nits
from histogram_quantile import binned_percentile

HIST_SIZE = 12 + 4 * 64 + 4 * (128 + 32 + 32)
GET_HIST_BINS = (1 << 30) | (HIST_SIZE << 16) | (ord('C') << 8) | 0x26
CALIBRATION = Path(__file__).with_name('histogram-calibration.json')
_next_enable_check = 0.0


class Observation(NamedTuple):
    average_nits: object = None
    percentile_nits: object = None
    source: object = None
    interval: object = None
    rank: int = 80
    reason: object = None


def read_snapshot():
    with open('/dev/amvecm', 'rb', buffering=0) as dev:
        data = bytearray(HIST_SIZE)
        fcntl.ioctl(dev, GET_HIST_BINS, data, True)
    power, total, count = struct.unpack_from('=III', data)
    bins = struct.unpack_from('=64H', data, 12)
    return power, total, count, bins


@lru_cache(maxsize=1)
def qualified_routes():
    try:
        calibration = json.loads(CALIBRATION.read_text())
        routes = calibration['routes']
        if not isinstance(routes, list) or not routes:
            return ()
        expected = calibration['platform']
        model = Path('/proc/device-tree/model').read_bytes().rstrip(b'\x00').decode()
        compatible = Path('/proc/device-tree/compatible').read_bytes().decode().strip('\x00').split('\x00')
        release = dict(line.split('=', 1) for line in Path('/etc/os-release').read_text().splitlines() if '=' in line)
        # Device-tree lists are NUL separated. Ignore formatting spaces around
        # the vendor comma while still requiring the complete SoC identifier.
        compatible = {','.join(part.strip() for part in item.split(',')) for item in compatible}
        soc = ','.join(part.strip() for part in expected['compatible'].split(','))
        if (model != expected['model'] or soc not in compatible
                or release.get('BUILD_ID', '').strip('"') != expected['build_id']):
            return ()
        return tuple(dict(route, restore_s6_histogram=expected.get('restore_s6_histogram') is True)
                     for route in routes)
    except (OSError, ValueError, KeyError, TypeError):
        return ()


def matching_route(context, parsed):
    if not isinstance(context, dict):
        return None
    config = parsed.get('config') or {}
    keys = ('input_profile', 'hdmi_output', 'codec', 'width', 'height')
    for route in qualified_routes():
        if not all(route.get(key) == context.get(key) and context.get(key) is not None for key in keys):
            continue
        if ('output_width' in route and
                (context.get('output_width') != route['output_width'] or context.get('output_height') != route['output_height'])):
            continue
        if 'refresh_hz' in route:
            refresh = context.get('refresh_hz')
            if type(refresh) not in (float, int) or not route['refresh_hz'][0] <= refresh <= route['refresh_hz'][1]:
                continue
        if route['input_profile'] == 'dolbyvision':
            if (not route.get('dv') or
                    any(config.get(key) != value for key, value in route['dv'].items())):
                continue
            if 'structure' in route and parsed.get('structure') != route['structure']:
                continue
            if route.get('requires_fel'):
                header = (parsed.get('rpu') or {}).get('header') or {}
                if header.get('disable_residual_flag') is not False:
                    continue
        return route
    return None


def _read_register(log, address):
    # The driver's rv command prints the register synchronously to the kernel log.
    log.seek(0, os.SEEK_END)
    Path('/sys/class/amvecm/reg').write_text(f'rv {address:x}\n')
    prefix = f'VPU[0x{address:04x}]=0x'.encode()
    for _ in range(16):
        record = log.read(8192)
        if not record:
            break
        header, _, message = record.rstrip().partition(b';')
        if header.split(b',', 1)[0] == b'6' and message.startswith(prefix):
            return int(message[len(prefix):], 16)
    return None


def _enable_if_disabled(route):
    global _next_enable_check
    now = time.monotonic()
    if not route.get('restore_s6_histogram') or now < _next_enable_check:
        return
    _next_enable_check = now + 30
    try:
        selector = Path('/proc/device-tree/amlvecm/hist_sel')
        if ((selector.exists() and selector.read_bytes() != bytes(4)) or
                Path('/sys/class/video/video_layer1_state').read_text().strip() != '1'):
            return
        with open('/dev/kmsg', 'rb', buffering=0,
                  opener=lambda path, flags: os.open(path, flags | os.O_NONBLOCK)) as log:
            if (_read_register(log, 0x2e28) != (route['height'] << 16 | route['width']) or
                    _read_register(log, 0x2e00) != 0 or _read_register(log, 0x2e2a) != 0):
                return
        # Repeat the vendor's vpp_get_hist_en() sequence. The next frame supplies fresh bins.
        _next_enable_check = now + 200
        port = Path('/sys/class/amvecm/pq_reg_rw')
        for command in ('bw 2e00 1 b 3', 'bw 2e00 1 0 1', 'w 2e2a ffffffff', 'bw 2e00 2 5 3'):
            port.write_text(command + '\n')
    except (OSError, ValueError):
        pass


def observe(context, parsed, *, need_p80, need_mean, percentile=80, auto_enable=False):
    """None means no qualified route. An empty observation means an invalid capture."""
    route = matching_route(context, parsed)
    if not route or not (need_p80 or need_mean and route.get('correct_mean')):
        return None
    try:
        power, total, count, bins = read_snapshot()
    except OSError as error:
        if auto_enable and need_p80 and error.errno == errno.EFAULT:
            _enable_if_disabled(route)
        return Observation(reason=f'video histogram ioctl errno={error.errno}')
    width, height = route['width'], route['height']
    pixels = width * height
    if auto_enable and need_p80 and power == 0 and route.get('hist_pow') == 2:
        _enable_if_disabled(route)
    if (power != route.get('hist_pow', power) or count != (pixels & ((1 << 22) - 1))
            or not 0 < pixels < (1 << 32) / 255 or total > 255 * pixels):
        return Observation(reason=f'video histogram counters power={power} count={count} sum={total}, '
                                  f'expected power={route.get("hist_pow")} count={pixels & ((1 << 22) - 1)}')
    black, span = route['pq_code_black'], route['pq_code_span']
    average = pq_nits((total / pixels - black) / span)
    if not need_p80:
        return Observation(average)
    limits = binned_percentile(bins, power, count, total, width, height, percentile=percentile,
                               layout_bins=route.get('layout_bins'))
    if limits is None:
        return Observation(average)
    # Only an interval is observable. Report its calibrated PQ-code midpoint.
    code = (limits[0] + limits[1]) / 2
    if not route['valid_code_min'] <= code <= route['valid_code_max']:
        return Observation(average)
    interval = dict(code_range=list(limits), nits_range=[pq_nits((x - black) / span) for x in limits])
    return Observation(average, pq_nits((code - black) / span), route['source'], interval, percentile)
