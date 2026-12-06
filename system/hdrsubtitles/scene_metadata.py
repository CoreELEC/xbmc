# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the luminance fields exposed by the decoder's current frame."""
import base64
import binascii
import ctypes
import json
from functools import lru_cache
from pathlib import Path

from model import pq_nits


@lru_cache(maxsize=1)
def bindings():
    try:
        lib = ctypes.CDLL(str(Path(__file__).with_name('libhdrsubtitle_metadata.so')))
    except OSError:
        return None
    args = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int]
    lib.hdr_subtitle_hdr10plus.argtypes = args + [ctypes.POINTER(ctypes.c_double)] * 3
    lib.hdr_subtitle_dovi.argtypes = args + [ctypes.POINTER(ctypes.c_int)] * 3
    return lib


def payload(fields, key):
    try:
        return base64.b64decode(fields.get(key, ''), validate=True)
    except (TypeError, ValueError, binascii.Error):
        return b''


def parse(wire, percentile):
    try:
        fields = json.loads(wire)
    except (ValueError, TypeError):
        return {}
    if not isinstance(fields, dict):
        return {}
    result = {'structure': fields.get('structure')}
    config = payload(fields, 'dovi.config')
    if len(config) >= 5:
        result['config'] = dict(profile=config[2] >> 1, compat_id=config[4] >> 4,
                                rpu_present=bool(config[3] & 4), el_present=bool(config[3] & 2),
                                bl_present=bool(config[3] & 1))
    lib = bindings()
    if lib is None:
        return result
    rpu = payload(fields, 'dovi.rpu')
    if rpu:
        avg, peak, residual = (ctypes.c_int(-1) for _ in range(3))
        for av1 in (False, True):
            if lib.hdr_subtitle_dovi(rpu, len(rpu), av1, ctypes.byref(avg), ctypes.byref(peak),
                                     ctypes.byref(residual)):
                result['rpu'] = {'header': {'disable_residual_flag': bool(residual.value)}}
                if 0 <= avg.value <= peak.value <= 4095:
                    result['rpu']['l1'] = dict(avg_nits=pq_nits(avg.value / 4095),
                                               max_nits=pq_nits(peak.value / 4095))
                break
    hdr = payload(fields, 'hdr10plus')
    if hdr:
        avg, peak, rank = (ctypes.c_double(-1) for _ in range(3))
        if lib.hdr_subtitle_hdr10plus(hdr, len(hdr), percentile, ctypes.byref(avg),
                                      ctypes.byref(peak), ctypes.byref(rank)):
            result['hdr10plus'] = dict(average_maxrgb=avg.value, peak=peak.value,
                                       distribution=[dict(percentage=percentile, nits=rank.value)])
    return result
