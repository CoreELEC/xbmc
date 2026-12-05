# SPDX-License-Identifier: GPL-2.0-or-later
import errno
import json
import sys
import unittest
from functools import partial
from pathlib import Path
from unittest.mock import mock_open, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'system/hdrsubtitles'))

import amlogic_histogram
import worker
from model import choose_driver, target_nits


class SceneMeasurements(unittest.TestCase):
    def test_hdr10plus_metadata_without_a_histogram_provider(self):
        parsed = {'hdr10plus': {'average_maxrgb': 20, 'peak': 150,
                                'distribution': [{'percentage': 95, 'nits': 48}]}}
        with patch.object(worker.scene_metadata, 'parse', return_value=parsed):
            result = worker.measure('hdr10plus', '', include_p80=True, percentile=95)
        source, average, peak, percentile, origin = result
        self.assertEqual((source, origin), ('HDR10+ MaxRGB', 'hdr10plus_maxrgb'))
        driver, value = choose_driver('p95', average, peak, percentile)
        self.assertEqual(target_nits(value, driver=driver), 48)

    def test_unknown_firmware_never_opens_histogram_driver(self):
        calibration = amlogic_histogram.CALIBRATION.read_text()
        with patch.object(Path, 'read_bytes', side_effect=[b'Ugoos AM9 Pro\0', b'amlogic,s6\0']), \
             patch.object(Path, 'read_text', side_effect=[calibration, 'BUILD_ID=unknown']), \
             patch.object(amlogic_histogram, 'read_snapshot') as read:
            amlogic_histogram.qualified_routes.cache_clear()
            self.addCleanup(amlogic_histogram.qualified_routes.cache_clear)
            result = worker.measure('hdr10', '{}', include_p80=True, hardware_context={},
                                    observe_histogram=partial(amlogic_histogram.observe, auto_enable=True))
            self.assertEqual(result, ('fixed fallback', None, None, None, None))
            read.assert_not_called()

    def test_driver_failure_preserves_valid_metadata(self):
        parsed = {'rpu': {'l1': {'avg_nits': 12, 'max_nits': 94}}}
        route = dict(width=3840, height=2160, restore_s6_histogram=True)
        with patch.object(worker.scene_metadata, 'parse', return_value=parsed), \
             patch.object(amlogic_histogram, 'matching_route', return_value=route), \
             patch.object(amlogic_histogram, 'read_snapshot', side_effect=OSError(errno.EFAULT, 'disabled')), \
             patch.object(amlogic_histogram, '_next_enable_check', 0), \
             patch.object(Path, 'exists', side_effect=PermissionError):
            result = worker.measure('dolbyvision', '', include_p80=True, percentile=95,
                                    observe_histogram=partial(amlogic_histogram.observe, auto_enable=True))
        self.assertEqual(result, ('Dolby Vision L1', 12, 94, None, None))


class HistogramRecovery(unittest.TestCase):
    def setUp(self):
        calibration = json.loads(amlogic_histogram.CALIBRATION.read_text())
        self.route = dict(calibration['routes'][0],
                          restore_s6_histogram=calibration['platform']['restore_s6_histogram'])

    def test_only_missing_percentile_with_recovery_enabled_triggers_a_probe(self):
        pixels = self.route['width'] * self.route['height']
        count = pixels % (1 << 22)
        bins = [0] * 64
        bins[16] = 65535  # All pixels at code 64 saturate this one 16-bit counter.
        healthy = (2, pixels * 64, count, bins)
        stale = (0, pixels * 64, count, bins)
        disabled = OSError(errno.EFAULT, 'disabled')
        for sample, rank, enabled, recover in (
                (healthy, True, True, False), (healthy, True, False, False),
                (disabled, True, True, True), (stale, True, True, True),
                (disabled, True, False, False), (disabled, False, True, False),
                (OSError(errno.ENODEV, 'missing'), True, True, False)):
            with self.subTest(sample=type(sample), rank=rank, enabled=enabled, recover=recover), \
                 patch.object(amlogic_histogram, 'matching_route', return_value=self.route), \
                 patch.object(amlogic_histogram, 'read_snapshot') as read, \
                 patch.object(amlogic_histogram, '_enable_if_disabled') as enable:
                if isinstance(sample, OSError):
                    read.side_effect = sample
                else:
                    read.return_value = sample
                obs = amlogic_histogram.observe({}, {}, need_p80=rank, need_mean=True,
                                            percentile=95, auto_enable=enabled)
                self.assertEqual(enable.call_count, int(recover))
                self.assertEqual(obs.percentile_nits is not None, sample == healthy)

    def test_only_exact_disabled_registers_receive_the_vendor_sequence_once(self):
        size = self.route['height'] << 16 | self.route['width']
        expected = ['bw 2e00 1 b 3', 'bw 2e00 1 0 1', 'w 2e2a ffffffff', 'bw 2e00 2 5 3']
        for dimensions, control, clock, commands in (
                (size, 0, 0, expected), (size, 1, 0, []), (size, 0, 1, []),
                (size, None, 0, []), (size, 0, None, []), (size - 1, 0, 0, [])):
            values = {0x2e28: dimensions, 0x2e00: control, 0x2e2a: clock}
            with self.subTest(registers=values), patch.object(amlogic_histogram, '_next_enable_check', 0), \
                 patch.object(Path, 'exists', return_value=False), \
                 patch.object(Path, 'read_text', return_value='1'), \
                 patch('builtins.open', mock_open()), \
                 patch.object(amlogic_histogram, '_read_register', side_effect=lambda log, addr: values[addr]), \
                 patch.object(Path, 'write_text', autospec=True) as write:
                amlogic_histogram._enable_if_disabled(self.route)
                amlogic_histogram._enable_if_disabled(self.route)
                self.assertEqual([call.args for call in write.call_args_list],
                                 [(Path('/sys/class/amvecm/pq_reg_rw'), cmd + '\n') for cmd in commands])


if __name__ == '__main__':
    unittest.main()
