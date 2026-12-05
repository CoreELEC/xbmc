# SPDX-License-Identifier: GPL-2.0-or-later
"""Kodi-owned HDR subtitle controller for supported HDR renderers."""
import json
import math
import os
import re
import select
import subprocess
import sys
import time
from functools import lru_cache
from pathlib import Path
from string import Formatter
from typing import NamedTuple
from types import MappingProxyType

import xbmc
import xbmcgui
import xbmcvfs

APP = Path(xbmcvfs.translatePath(os.path.dirname(__file__)))
if str(APP) not in sys.path:
    sys.path.insert(0, str(APP))

from model import PERCENTILES, Filter, bound_slider, choose_driver, slider_nits, valid_bounds

SETTING = 'videoscreen.guipeakluminance'
STATUS = 'AdaptiveHDRSubtitles.Status'
PGS_ACTIVE = 'AdaptiveHDRSubtitles.PGSActive'
PRESERVE_PQ_PGS = 'AdaptiveHDRSubtitles.PreservePqPgs'
BRIGHTNESS_INFO = 'AdaptiveHDRSubtitles.BrightnessInfo'
SCENE_INFO = 'AdaptiveHDRSubtitles.SceneInfo'
APPLIED_GUI_WHITE = 'AdaptiveHDRSubtitles.AppliedGuiWhiteNits'
SUBTITLE_SUPPORTED = 'AdaptiveHDRSubtitles.SubtitleWhiteSupported'
SUBTITLE_WHITE = 'AdaptiveHDRSubtitles.SubtitleWhiteNits'
APPLIED_SUBTITLE_WHITE = 'AdaptiveHDRSubtitles.AppliedSubtitleWhiteNits'
SUBTITLE_DRAW_MS = 'AdaptiveHDRSubtitles.SubtitleWhiteLastDrawMs'
HDR_STATUS = Path('/sys/class/amhdmitx/amhdmitx0/hdmi_hdr_status')
HOME = xbmcgui.Window(10000)
READY = 'AdaptiveHDRSubtitles.CoreRuntimeReady'
SNAPSHOT = 'AdaptiveHDRSubtitles.CoreSettings'
STOPPED_THROUGH = 'AdaptiveHDRSubtitles.CoreStoppedThrough'
PREFIX = 'subtitles.hdradaptive'
BOOL_KEYS = {'adaptiveenabled', 'debug_info', 'autohistogram'}
INT_VALUES = {
    'scenestat': (0, 1, 3, 4), 'videopercentile': range(1, 101),
    'sampleintervalms': range(250, 2001, 250), 'iirweight': range(1, 101),
    'curvemode': (0, 1), 'prominence': range(75, 151, 5), 'peakprominence': range(15, 151, 5),
    'p80prominence': range(15, 151, 5), 'averagelift': range(101), 'curvefloor': range(10000),
    'curveceiling': range(1, 10001), 'curvemidpoint': range(1, 10000), 'curvesaturation': range(2, 10001),
    'dvpolicy': (0, 1, 2), 'hdr10policy': (0, 1, 2), 'hdr10pluspolicy': (0, 1, 2),
}
SETTINGS = MappingProxyType({})
DRIVERS = {0: 'average', 1: 'peak', 2: 'peak', 3: 'blend'}
DRIVER_LABELS = {'average': (42136, 'avg'), 'peak': (42137, 'peak'), 'blend': (42139, 'blend')}
P80_SOURCES = {'hardware_luma': (42160, 'video luma'), 'hardware_dv_plane': (42163, 'DV plane est.'),
               'hdr10plus_maxrgb': (42162, 'MaxRGB')}


class HeldFrame(NamedTuple):
    context: tuple
    filter: Filter
    source: tuple
    mode: str
    measurements: dict
    setting: int


def optional_nits(value):
    return value if type(value) in (int, float) and 0 <= value <= 10000 and math.isfinite(value) else None


def property_nits(name, low, high):
    try:
        value = float(HOME.getProperty(name))
    except (TypeError, ValueError):
        return None
    return value if low <= value <= high else None


def p80_interval(value, p80):
    if isinstance(value, dict):
        codes, nits = value.get('code_range'), value.get('nits_range')
        if (isinstance(codes, list) and len(codes) == 2 and all(type(x) is int for x in codes)
                and 0 <= codes[0] <= codes[1] <= 255 and isinstance(nits, list) and len(nits) == 2
                and all(optional_nits(x) is not None for x in nits) and nits[0] <= p80 <= nits[1]):
            return dict(code_range=codes, nits_range=nits)
    return None


def display_nits(value):
    if value is None:
        return '—'
    if 0 < value < .05:
        return '<0.1'
    return format(value, '.1f' if value < 100 else '.0f')


def home_text(key, value):
    if HOME.getProperty(key) != value:
        if value:
            HOME.setProperty(key, value)
        else:
            HOME.clearProperty(key)


@lru_cache(maxsize=64)
def format_fields(template):
    return frozenset((name, spec, conversion) for _, name, spec, conversion in Formatter().parse(template)
                     if name is not None)


def translated(identifier, fallback, **values):
    try:
        text = xbmc.getLocalizedString(identifier)
    except (KeyError, RuntimeError, TypeError, ValueError):
        text = None
    if not isinstance(text, str) or not text.strip() or text.strip() == str(identifier):
        text = fallback
    if not values:
        return text
    # Require the current set of named fields, conversions and precision.
    try:
        if text != fallback and format_fields(text) == format_fields(fallback):
            return text.format(**values)
    except (KeyError, IndexError, TypeError, ValueError, AttributeError):
        pass
    return fallback.format(**values)


def parse_settings(wire):
    data = json.loads(wire)
    if not isinstance(data, dict) or set(data) != {PREFIX + k for k in BOOL_KEYS | INT_VALUES.keys()}:
        raise ValueError('Invalid native HDR settings snapshot keys')
    values = {k[len(PREFIX):]: value for k, value in data.items()}
    if any(type(values[k]) is not bool for k in BOOL_KEYS):
        raise ValueError('Invalid native HDR boolean setting')
    if any(type(values[k]) is not int or values[k] not in allowed for k, allowed in INT_VALUES.items()):
        raise ValueError('Invalid native HDR integer setting')
    return MappingProxyType(values)


PROFILE_SETTINGS = {'dolbyvision': 'dvpolicy', 'hdr10': 'hdr10policy', 'hdr10plus': 'hdr10pluspolicy'}
PROFILE_LABELS = {'dolbyvision': 'Dolby Vision', 'hdr10': 'HDR10', 'hdr10plus': 'HDR10+'}


def selected_policy(profile):
    return {0: 'regular', 1: 'all', 2: 'none'}[SETTINGS[PROFILE_SETTINGS[profile]]]


def selected_driver():
    value = SETTINGS['scenestat']
    return DRIVERS[value] if value in DRIVERS else f"p{SETTINGS['videopercentile']}"


def poll_delay(interval, elapsed):
    """Account for completed work; a missed deadline starts a fresh interval."""
    return interval - elapsed if 0 <= elapsed < interval else interval


def hdr10plus_payload(wire):
    if not wire or '"hdr10plus"' not in wire:
        return False
    try:
        payload = json.loads(wire).get('hdr10plus')
        return isinstance(payload, str) and bool(payload.strip())
    except (ValueError, TypeError, AttributeError):
        return False


def rpc(method, params):
    result = json.loads(xbmc.executeJSONRPC(json.dumps(dict(jsonrpc='2.0', id=1, method=method, params=params))))
    if 'error' in result:
        raise RuntimeError(result['error']['message'])
    return result['result']


def slider():
    return rpc('Settings.GetSettingValue', {'setting': SETTING})['value']


def shared_bounds():
    return valid_bounds(SETTINGS['curvefloor'], SETTINGS['curveceiling'])


def curve_settings(effective_driver, bounds):
    if SETTINGS['curvemode'] == 1:
        return 100, (*bounds, SETTINGS['curvemidpoint'], SETTINGS['curvesaturation']), 0
    if effective_driver == 'peak':
        return SETTINGS['peakprominence'], None, 0
    if effective_driver in PERCENTILES:
        return SETTINGS['p80prominence'], None, 0
    return SETTINGS['prominence'], None, SETTINGS['averagelift']


class Parser:
    def __init__(self):
        self.child = None
        self.retry_after = 0
        self.fallback = None
        self.next_diagnostic_log = 0
        self.last_peak = None
        self.last_percentile_rank = self.last_percentile_nits = self.last_percentile_source = self.last_percentile_range = None

    def close(self):
        child, self.child = self.child, None
        if child is None:
            return
        try:
            child.stdin.close()
        except BrokenPipeError:
            pass
        try:
            child.wait(timeout=0.25)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
        finally:
            child.stdout.close()

    def report_fallback(self, detail, kind, context):
        self.fallback = {**detail, 'input': kind}
        if isinstance(context, dict):
            self.fallback.update({k: v for k, v in context.items() if k in
                                  ('hdmi_output','codec','width','height','output_width','output_height','refresh_hz')})
        now = time.monotonic()
        if now >= self.next_diagnostic_log:
            self.next_diagnostic_log = now + 30
            xbmc.log('HDR subtitle measurement: ' + json.dumps(self.fallback), xbmc.LOGWARNING)

    def sample(self, kind, wire, *, include_p80=False, hardware_context=None, percentile=80):
        self.last_peak = None
        self.last_percentile_rank = self.last_percentile_nits = self.last_percentile_source = self.last_percentile_range = None
        if time.monotonic() < self.retry_after:
            return 'fixed fallback', None, 0
        try:
            if self.child is None:
                self.child = subprocess.Popen(['/usr/bin/python3', '-B', '-u', str(APP / 'worker.py')],
                                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
            request = json.dumps(dict(kind=kind, wire=wire, include_peak=True, diagnostics=True,
                                      include_p80=include_p80, include_p80_range=include_p80,
                                      auto_enable=(include_p80 and SETTINGS['autohistogram'] and
                                                   xbmc.getInfoLabel('Player.Process(videodecoder)') == 'am-h265'),
                                      hardware_context=hardware_context, percentile=percentile)).encode() + b'\n'
            pending = memoryview(request)
            deadline = time.monotonic() + 0.5
            while pending:
                if not select.select([], [self.child.stdin], [], max(0, deadline - time.monotonic()))[1]:
                    raise TimeoutError('parser input timeout')
                # A pipe reported writable can accept at least PIPE_BUF bytes without blocking.
                written = os.write(self.child.stdin.fileno(), pending[:select.PIPE_BUF])
                pending = pending[written:]
            reply = bytearray()
            while not reply.endswith(b'\n'):
                if not select.select([self.child.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
                    raise TimeoutError('parser output timeout')
                chunk = os.read(self.child.stdout.fileno(), 1024)
                if not chunk or len(reply) + len(chunk) > 1024:
                    raise ValueError('invalid parser response')
                reply.extend(chunk)
            result = json.loads(reply)
            detail = None
            if isinstance(result, dict):
                detail, result = result.get('fallback'), result.get('sample')
            if not isinstance(result, list) or len(result) != (8 if include_p80 else 4):
                raise ValueError('unexpected parser response')
            source, scene, cpu_ms = result[:3]
            if not isinstance(source, str) or not math.isfinite(cpu_ms):
                raise ValueError('invalid parser response')
            if scene is not None and (not math.isfinite(scene) or not 0 <= scene <= 10000):
                raise ValueError('invalid scene measurement')
            if scene is None:
                self.report_fallback(detail if isinstance(detail, dict) else {'reason': 'worker returned no scene'},
                                     kind, hardware_context)
            else:
                self.fallback = None
            if scene is not None:
                self.last_peak = optional_nits(result[3])
            if (scene is not None and include_p80 and type(result[7]) is int and result[7] == percentile
                    and isinstance(result[5], str) and result[5] in P80_SOURCES):
                value = optional_nits(result[4])
                if value is not None:
                    self.last_percentile_rank, self.last_percentile_nits, self.last_percentile_source = percentile, value, result[5]
                    if result[5] in ('hardware_luma', 'hardware_dv_plane'):
                        self.last_percentile_range = p80_interval(result[6], value)
            return source, scene, cpu_ms
        except (OSError, RuntimeError, TypeError, ValueError) as error:
            self.report_fallback({'reason': 'worker transport: ' + str(error)[:160],
                                  'child_exit': self.child.poll() if self.child else None}, kind, hardware_context)
            self.close()
            self.retry_after = time.monotonic() + 10
            return 'fixed fallback', None, 0


class Controller:
    def __init__(self):
        self.gui_slider = None
        self.virtual_slider = None
        self.subtitle_request = self.subtitle_since_ms = None
        self.title = None
        self.position = None
        self.filter = Filter()
        self.source = None
        self.parser = Parser()
        self.histogram_context = None
        self.missing = 0
        self.missing_since = None
        self.poll_interval_s = 1.0
        self.held_mode = None
        self.measurements = None
        self.stream = self.profile = self.parked = None
        self.video = {}
        self.stream_verified = False
        self.clear_info()
        self.release_subtitle()
        HOME.clearProperty(PGS_ACTIVE)
        home_text(PRESERVE_PQ_PGS, '')
        HOME.clearProperty(STATUS)

    def restore(self, current=None):
        self.release_subtitle()
        self.clear_info()
        self.held_mode = None
        self.measurements = None
        self.parked = None
        HOME.clearProperty(PGS_ACTIVE)
        home_text(PRESERVE_PQ_PGS, '')
        self.filter = Filter()
        self.source = None
        self.virtual_slider = None
        self.histogram_context = None
        self.missing = 0
        self.missing_since = None
        return current

    def release_subtitle(self):
        home_text(SUBTITLE_WHITE, '')
        self.subtitle_request = self.subtitle_since_ms = None

    def native_subtitle_state(self, request):
        """One native target, tied to a fresh receipt for this request epoch."""
        requested = None if request is None else round(max(5.0, min(1000.0, request)), 6)
        if requested is None:
            self.release_subtitle()
        else:
            if requested != self.subtitle_request:
                self.subtitle_since_ms = math.ceil(time.monotonic() * 1000)
                self.subtitle_request = requested
            home_text(SUBTITLE_WHITE, f'{requested:.6f}')
        text_ms = HOME.getProperty(SUBTITLE_DRAW_MS)
        age = applied = None
        if (self.subtitle_since_ms is not None and isinstance(text_ms, str) and text_ms.isascii()
                and text_ms.isdigit() and len(text_ms) <= 18):
            draw = int(text_ms)
            now = time.monotonic() * 1000
            if draw > 0 and self.subtitle_since_ms <= draw <= now and now - draw <= 2500:
                age = (now - draw) / 1000
                value = property_nits(APPLIED_SUBTITLE_WHITE, 5, 1000)
                if (value is not None and abs(value - requested) <= max(.001, requested * .00001)
                        and HOME.getProperty(SUBTITLE_DRAW_MS) == text_ms):
                    applied = value
        nominal_gui = slider_nits(self.gui_slider)
        gui_draw = property_nits(APPLIED_GUI_WHITE, 5, 10000)
        return dict(actuator='native_subtitle', gui_slider=self.gui_slider,
                    gui_white_nits=gui_draw if gui_draw is not None else nominal_gui,
                    gui_white_source='native_draw' if gui_draw is not None else 'slider_reference',
                    subtitle_slider=self.virtual_slider, subtitle_requested_nits=requested,
                    subtitle_applied_nits=applied, subtitle_draw_age_s=age, applied_nits=applied,
                    slider_nits=nominal_gui, native_applied_nits=gui_draw, low_white_supported=False,
                    low_white_requested_nits=None, white_report_pending=requested is not None and applied is None)

    def clear_info(self):
        for key in (SCENE_INFO, BRIGHTNESS_INFO):
            home_text(key, '')

    def publish_live_info(self, mode, current, policy, holding=False):
        requested_white = slider_nits(current)
        if current == 0 and self.filter.target_nits < requested_white:
            requested_white = self.filter.target_nits
        white = self.native_subtitle_state(requested_white)
        baseline = self.gui_slider
        debug = SETTINGS['debug_info']
        if debug:
            mode_text = translated(42005 if mode == 'Standard' else 42006, mode)
            if holding:
                scene_text = (42148, 'Held {source} · avg {average} · max {peak} nit · drive {driver}')
            else:
                scene_text = (42147, '{source} · avg {average} · max {peak} nit · drive {driver}')
            label = {'Dolby Vision L1': 'DV L1', 'HDR10+ MaxRGB': 'HDR10+ MaxRGB',
                     'HDR10 histogram': translated(42124, 'HDR10 hist')}.get(self.source[2], self.source[2])
            effective = self.measurements['driver_effective']
            driver_label = effective.upper() if effective in PERCENTILES else translated(*DRIVER_LABELS[effective])
            if self.measurements['driver_fallback']:
                driver_label += '*'
            scene_fields = dict(source=label, average=display_nits(self.measurements['scene_avg_nits']),
                                peak=display_nits(self.measurements['scene_peak_nits']), driver=driver_label)
            if 'scene_percentile' in self.measurements:
                measured = display_nits(self.measurements['scene_percentile_nits'])
                metric_source = self.measurements['scene_percentile_source']
                if metric_source in P80_SOURCES:
                    if self.measurements['scene_percentile_approximate']:
                        measured = '≈' + measured
                    measured += ' (' + translated(*P80_SOURCES[metric_source]) + ')'
                scene_fields.update(rank=f"P{self.measurements['scene_percentile']}", measurement=measured)
                scene_text = ((42181, 'Held {source} · avg {average} · max {peak} · {rank} {measurement} nit · drive {driver}') if holding else
                              (42180, '{source} · avg {average} · max {peak} · {rank} {measurement} nit · drive {driver}'))
            home_text(SCENE_INFO, translated(*scene_text, **scene_fields))
            gui_label = translated(42226, 'UI') if white['gui_white_source'] == 'native_draw' else translated(42227, 'UI ref')
            if white['subtitle_applied_nits'] is None:
                brightness = ((42221, 'Held {mode} · subtitle request {sub:.0f} · {gui_label} {gui:.0f} nit') if holding else
                              (42220, '{mode} · subtitle request {sub:.0f} · {gui_label} {gui:.0f} nit'))
                subtitle_value = white['subtitle_requested_nits']
            else:
                brightness = ((42223, 'Held {mode} · subtitle {sub:.0f} · {gui_label} {gui:.0f} nit') if holding else
                              (42222, '{mode} · subtitle {sub:.0f} · {gui_label} {gui:.0f} nit'))
                subtitle_value = white['subtitle_applied_nits']
            message = translated(*brightness, mode=mode_text, sub=subtitle_value, gui_label=gui_label, gui=white['gui_white_nits'])
            home_text(BRIGHTNESS_INFO, message)
        else:
            self.clear_info()
        configured = selected_driver() if holding else self.measurements['driver_requested']
        return dict(curve=mode, target_nits=self.filter.target_nits, baseline_slider=baseline,
                    baseline_nits=slider_nits(baseline),
                    debug_info=debug, holding=holding, adaptiveenabled=True,
                    input_profile=self.profile, profile_policy=policy, preserve_pq_pgs=policy == 'regular',
                    poll_interval_s=self.poll_interval_s, driver_configured=configured, percentile_configured=PERCENTILES.get(configured),
                    percentile_pending=PERCENTILES.get(configured) != self.measurements.get('scene_percentile'),
                    driver_pending=configured != self.measurements['driver_requested'], **white, **self.measurements)

    def identify_input(self, title, kind, wire):
        # Kodi can expose both HDR10+ and its HDR10 base as "hdr10". A nonempty
        # dynamic payload is positive input evidence even on an HDR10 HDMI link.
        try:
            video = rpc('Player.GetProperties', {'playerid': 1, 'properties': ['currentvideostream']})
            self.video = video.get('currentvideostream') or {}
            index = self.video.get('index')
        except (OSError, RuntimeError, ValueError, TypeError, AttributeError):
            index = None
            self.video = {}
        family = 'dv' if kind == 'dolbyvision' else 'pq'
        self.stream_verified = type(index) is int and index >= 0
        if not self.stream_verified:
            index = self.stream[2] if self.stream and self.stream[:2] == (title, family) else None
        stream = (title, family, index)
        if stream != self.stream:
            self.stream = stream
            self.source = self.profile = self.parked = None
        if kind == 'dolbyvision':
            self.profile = 'dolbyvision'
        elif kind == 'hdr10plus' or self.profile == 'hdr10plus' or hdr10plus_payload(wire):
            self.profile = 'hdr10plus'
        else:
            self.profile = 'hdr10'
        return selected_policy(self.profile)

    def set_virtual_slider(self, target):
        self.virtual_slider = target
        return target

    def suspend(self, current, enabled, policy, paused_context):
        self.release_subtitle()
        snapshot = None
        if (enabled and paused_context and self.held_mode and self.source and self.virtual_slider == current
                and self.source[:2] == (self.profile, paused_context[2])):
            snapshot = HeldFrame(paused_context, self.filter, self.source, self.held_mode, self.measurements,
                                 current)
        if self.virtual_slider is not None or self.source is not None:
            current = self.restore(current)
            if snapshot:
                self.parked = snapshot
        else:
            for key in (PGS_ACTIVE, PRESERVE_PQ_PGS, SCENE_INFO):
                home_text(key, '')
        if not enabled:
            self.parked = None
        debug = SETTINGS['debug_info']
        current = self.gui_slider
        white = self.native_subtitle_state(None)
        message = ''
        if debug:
            template = ((42224, '{profile} · policy off · UI white {gui:.0f} nit') if enabled
                        else (42225, 'Adaptive subtitles off · UI white {gui:.0f} nit'))
            message = translated(*template, profile=PROFILE_LABELS[self.profile], gui=white['gui_white_nits'])
        home_text(BRIGHTNESS_INFO, message)
        home_text(STATUS, json.dumps(dict(source='profile none' if enabled else 'adaptive off', adaptiveenabled=enabled,
                                          input_profile=self.profile, profile_policy=policy, debug_info=debug, holding=False,
                                          slider=current, preserve_pq_pgs=False, **white)))

    def inactive(self):
        HOME.clearProperty(STATUS)
        self.restore()
        self.stream = self.profile = None

    def tick(self):
        self.poll_interval_s = 1.0
        player = xbmc.Player()
        if not player.isPlayingVideo():
            self.inactive()
            self.title = self.position = None
            return
        kind = xbmc.getInfoLabel('VideoPlayer.HdrType').lower()
        title, position = player.getPlayingFile(), player.getTime()
        if title != self.title:
            self.restore()
            self.title = title
            self.position = None
        if self.position is not None and (position < self.position - 1 or position > self.position + 4):
            self.filter.scene = None
            if self.histogram_context is None:
                self.source = None
        self.position = position
        if kind not in ('hdr10', 'hdr10plus', 'dolbyvision') or not xbmc.getCondVisibility('VideoPlayer.SubtitlesEnabled'):
            self.inactive()
            return
        try:
            output = HDR_STATUS.read_text().strip().lower()
        except OSError:
            self.inactive()
            return
        pq_output = 'hdr10' in output or 'st2084' in output
        if not ('dolbyvision' in output or pq_output):
            self.inactive()
            return

        wire = xbmc.getInfoLabel('Player.Process(video.subtitlemetadata)')
        policy = self.identify_input(title, kind, wire)
        paused = xbmc.getCondVisibility('Player.Paused')
        paused_context = (self.stream, self.profile, output, position) if paused and self.stream_verified else None
        self.gui_slider = slider()
        if HOME.getProperty(SUBTITLE_SUPPORTED) != '1':
            self.inactive()
            home_text(STATUS, json.dumps(dict(source='native subtitle path unavailable', actuator='native_unavailable',
                                              gui_slider=self.gui_slider, subtitle_requested_nits=None, subtitle_applied_nits=None)))
            return
        current = self.virtual_slider if self.virtual_slider is not None else self.gui_slider
        if self.parked:
            context = self.parked.context
            if (not paused_context or context[:3] != paused_context[:3] or abs(context[3] - position) > .12):
                self.parked = None
        enabled = SETTINGS['adaptiveenabled']
        if not enabled or policy == 'none':
            self.suspend(current, enabled, policy, paused_context)
            return

        if paused:
            bounds = shared_bounds()
            if self.parked:
                held = self.parked
                self.filter, self.source, self.held_mode = held.filter, held.source, held.mode
                self.measurements = held.measurements
                self.parked = None
                current = self.set_virtual_slider(bound_slider(held.setting, bounds))
            if self.held_mode is not None and self.source is not None and self.source[:2] == (self.profile, output):
                current = self.set_virtual_slider(bound_slider(current, bounds))
                self.filter.target_nits = max(bounds[0], min(bounds[1], self.filter.target_nits))
                self.measurements.update(floor_nits=bounds[0], ceiling_nits=bounds[1])
                home_text(PRESERVE_PQ_PGS, '1' if policy == 'regular' else '')
                home_text(PGS_ACTIVE, '1')
                live = self.publish_live_info(self.held_mode, current, policy, holding=True)
                home_text(STATUS, json.dumps(dict(source='paused', held_source=self.source[2], held_filtered=self.filter.scene,
                                                  slider=current, **live)))
            else:
                self.restore(current)
                home_text(STATUS, json.dumps(dict(source='paused', input_profile=self.profile, profile_policy=policy,
                                                  holding=False, preserve_pq_pgs=False)))
            return

        requested = selected_driver()
        self.poll_interval_s = SETTINGS['sampleintervalms'] / 1000.0
        weight = SETTINGS['iirweight']
        context = dict(input_profile=self.profile, hdmi_output=output, width=self.video.get('width'),
                       height=self.video.get('height'), codec=self.video.get('codec'))
        rank = PERCENTILES.get(requested)
        if rank is not None or (pq_output and self.profile in ('hdr10', 'hdr10plus') and context['width'] == 3840):
            screen = xbmc.getInfoLabel('System.ScreenMode')
            mode = re.match(r'^\s*(\d+)\s*[x×]\s*(\d+)\s*@\s*(\d+(?:[.,]\d+)?)', screen)
            if mode:
                context.update(output_width=int(mode[1]), output_height=int(mode[2]), refresh_hz=float(mode[3].replace(',', '.')))
        source, scene, cpu_ms = self.parser.sample(kind, wire,
                                                    include_p80=rank is not None, hardware_context=context, percentile=rank or 80)
        sampled = time.monotonic()
        timing = dict(sample_interval_s=self.poll_interval_s, sample_monotonic_s=sampled, iir_weight_pct=weight)
        if source == 'HDR10+ MaxRGB' and self.profile == 'hdr10':
            self.profile = 'hdr10plus'
            policy = selected_policy(self.profile)
            if policy == 'none':
                self.poll_interval_s = 1.0
                self.suspend(current, True, policy, None)
                return
        live = dict(input_profile=self.profile, profile_policy=policy, preserve_pq_pgs=False,
                    poll_interval_s=self.poll_interval_s, **timing)
        histogram_context = (self.stream, context, policy, requested, rank)
        missed_frame = (scene is None and
                        (self.parser.fallback or {}).get('histogram_route') == 'qualified')
        missed_rank = (source == 'HDR10 histogram' and rank is not None and
                       (self.parser.last_percentile_rank != rank or
                        optional_nits(self.parser.last_percentile_nits) is None))
        if (self.profile == 'hdr10' and self.source and self.held_mode
                and self.histogram_context == histogram_context and
                (missed_frame or (missed_rank and self.measurements['driver_effective'] == requested))):
            # The mean can remain readable while the percentile bins are empty after a seek.
            held = self.publish_live_info(self.held_mode, current, policy, holding=True)
            home_text(STATUS, json.dumps(dict(source='HDR10 histogram', scene=scene, slider=current,
                                              measurement_fallback=self.parser.fallback, **held)))
            return
        if self.profile == 'hdr10' and missed_rank:
            # A mean alone cannot initialize a user-selected picture percentile.
            source, scene = 'fixed fallback', None
        self.histogram_context = histogram_context if source == 'HDR10 histogram' and scene is not None else None
        if scene is None:
            live['measurement_fallback'] = self.parser.fallback
            self.release_subtitle()
            self.clear_info()
            self.held_mode = None
            self.measurements = None
            HOME.clearProperty(PGS_ACTIVE)
            home_text(PRESERVE_PQ_PGS, '')
            self.missing += 1
            if self.missing_since is None:
                self.missing_since = sampled
            if self.missing >= 2 and sampled - self.missing_since >= 1.0:
                current = self.restore(current)
        else:
            self.missing = 0
            self.missing_since = None
            peak = optional_nits(self.parser.last_peak)
            value = origin = interval = None
            if rank is not None and self.parser.last_percentile_rank == rank:
                value = optional_nits(self.parser.last_percentile_nits)
                origin, interval = self.parser.last_percentile_source, self.parser.last_percentile_range
            if value is None or origin not in P80_SOURCES:
                value = origin = interval = None
            effective, drive = choose_driver(requested, scene, peak, value)
            identity = (self.profile, output, source, requested, effective, origin)
            if identity != self.source:
                self.filter.scene = None
                self.source = identity
                self.subtitle_request = self.subtitle_since_ms = None
            bounds = shared_bounds()
            prominence, custom, lift = curve_settings(effective, bounds)
            target = self.filter.update(drive, sampled, current, prominence, custom,
                                        bounds=bounds, driver=effective, lift=lift,
                                        low_white=True, iir_weight=weight)
            current = self.set_virtual_slider(target)
            home_text(PRESERVE_PQ_PGS, '1' if policy == 'regular' else '')
            HOME.setProperty(PGS_ACTIVE, '1')
            self.held_mode = 'Standard' if custom is None else 'Custom'
            self.measurements = dict(scene_avg_nits=scene, scene_peak_nits=peak,
                                     driver_requested=requested, driver_effective=effective, driver_nits=drive,
                                     driver_fallback=requested != effective,
                                     floor_nits=bounds[0], ceiling_nits=bounds[1],
                                     effective_lift=lift if custom is None else None,
                                     effective_prominence=prominence if custom is None else None, **timing)
            if rank is not None:
                approximate = origin in ('hardware_luma', 'hardware_dv_plane')
                self.measurements.update(scene_percentile=rank, scene_percentile_nits=value, scene_percentile_source=origin,
                                         scene_percentile_approximate=approximate, scene_percentile_range=interval if approximate else None)
                if rank == 80:
                    self.measurements.update(scene_p80_nits=value, scene_p80_source=origin,
                                             scene_p80_approximate=approximate, scene_p80_range=interval if approximate else None)
            live = self.publish_live_info(self.held_mode, current, policy)
        home_text(STATUS, json.dumps(dict(source=source, scene=scene, filtered=self.filter.scene if scene is not None else None,
                                         slider=current, parser_ms=round(cpu_ms, 3), **live)))


def main(argv):
    global SETTINGS
    invocation = globals().get('__xbmcinvokerid__')
    if (globals().get('__xbmcaddonid__') != 'kodi.system.hdrsubtitles'
            or globals().get('__xbmcapiversion__') != '3.0.0'
            or type(invocation) is not int or invocation < 0):
        raise RuntimeError('HDR subtitle controller requires the Kodi firmware service context')
    monitor = xbmc.Monitor()
    if len(argv) != 3 or not argv[2].isascii() or not argv[2].isdecimal() or int(argv[2]) < 1:
        raise ValueError('Native HDR controller requires a positive invocation generation')
    generation = int(argv[2])

    def stopping():
        if monitor.abortRequested():
            return True
        through = HOME.getProperty(STOPPED_THROUGH)
        return through.isascii() and through.isdecimal() and int(through) >= generation

    if stopping():
        return
    last_wire = argv[1]
    SETTINGS = parse_settings(last_wire)
    controller = Controller()
    try:
        if stopping():
            return
        home_text(READY, '1')
        xbmc.log(f'HDR subtitle controller ready: invocation={invocation}, generation={generation}', xbmc.LOGINFO)
        while not stopping():
            started = time.monotonic()
            wire = HOME.getProperty(SNAPSHOT)
            if wire and wire != last_wire:
                try:
                    SETTINGS = parse_settings(wire)
                except (ValueError, TypeError):
                    xbmc.log('HDR subtitles: ignoring incomplete native settings snapshot', xbmc.LOGWARNING)
                last_wire = wire
            try:
                controller.tick()
            except (OSError, RuntimeError, ValueError) as error:
                controller.poll_interval_s = 1.0
                xbmc.log('Adaptive HDR Subtitles: ' + type(error).__name__, xbmc.LOGDEBUG)
                controller.inactive()
            monitor.waitForAbort(poll_delay(controller.poll_interval_s, time.monotonic() - started))
    finally:
        try:
            home_text(READY, '')
            controller.inactive()
        finally:
            controller.parser.close()


if __name__ == '__main__':
    main(sys.argv)
