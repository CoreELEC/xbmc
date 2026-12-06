# SPDX-License-Identifier: GPL-2.0-or-later
"""Controller tests with Kodi playback and window properties supplied by the fixture."""
import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch
from xml.etree import ElementTree


RUNTIME = Path(__file__).resolve().parents[3] / "system/hdrsubtitles"
PROFILE_URL = "https://plex.example.invalid:32400/library/parts/7/clip.mkv?X-Plex-Token=fixture"
DEFAULTS = {
    "adaptiveenabled": True, "debug_info": False, "autohistogram": True,
    "scenestat": 4, "videopercentile": 95, "sampleintervalms": 1000,
    "iirweight": 50, "curvemode": 0, "prominence": 125, "peakprominence": 50,
    "p80prominence": 100, "averagelift": 9, "curvefloor": 10, "curveceiling": 250,
    "curvemidpoint": 64, "curvesaturation": 240, "dvpolicy": 0,
    "hdr10policy": 0, "hdr10pluspolicy": 0,
}


class NativeControllerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        vfs = Mock()
        vfs.translatePath.side_effect = lambda path: path
        modules = {"xbmc": Mock(), "xbmcgui": Mock(), "xbmcvfs": vfs}
        # Keep this fixture isolated when run alongside the add-on's original suite.
        for name in ("model", "am9_native_test_service"):
            source = "service.py" if name == "am9_native_test_service" else "model.py"
            spec = importlib.util.spec_from_file_location(name, RUNTIME / source)
            modules[name] = importlib.util.module_from_spec(spec)
        path_patch = patch.object(sys, "path", sys.path.copy())
        path_patch.start()
        cls.addClassCleanup(path_patch.stop)
        module_patch = patch.dict(sys.modules, modules)
        module_patch.start()
        cls.addClassCleanup(module_patch.stop)
        for name in ("model", "am9_native_test_service"):
            module = modules[name]
            module.__spec__.loader.exec_module(module)
        cls.service = modules["am9_native_test_service"]

    def setUp(self):
        svc = self.service
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.hdmi = Path(temp.name) / "hdmi_hdr_status"
        self.hdmi.write_text("HDR10-GAMMA_ST2084")
        self.props = {svc.SUBTITLE_SUPPORTED: "1"}
        window = Mock()
        window.getProperty.side_effect = lambda key: self.props.get(key, "")
        window.setProperty.side_effect = self.props.__setitem__
        window.clearProperty.side_effect = lambda key: self.props.pop(key, None)
        self.kind, self.wire = "hdr10", "{}"
        self.title = PROFILE_URL
        self.stream_index = 0
        self.playing, self.subtitles, self.paused = True, True, False
        self.ui_slider, self.now, self.position = 40, 100.0, 30.0
        self.reading = ("HDR10 histogram", 20.0, 0.1)
        kodi = Mock()
        player = kodi.Player.return_value
        player.isPlayingVideo.side_effect = lambda: self.playing
        player.getPlayingFile.side_effect = lambda: self.title
        player.getTime.side_effect = lambda: self.position
        kodi.getInfoLabel.side_effect = lambda key: {
            "VideoPlayer.HdrType": self.kind,
            "Player.Process(video.subtitlemetadata)": self.wire, "System.ScreenMode": "3840 x 2160 @ 24.0",
        }.get(key, "")
        kodi.getCondVisibility.side_effect = lambda key: {
            "VideoPlayer.SubtitlesEnabled": self.subtitles, "Player.Paused": self.paused,
        }[key]
        kodi.getLocalizedString.return_value = ""
        kodi.executeJSONRPC.side_effect = self.json_rpc
        clock = Mock()
        clock.monotonic.side_effect = lambda: self.now
        for name, value in {"xbmc": kodi, "HOME": window, "HDR_STATUS": self.hdmi,
                            "time": clock, "SETTINGS": {}}.items():
            replacement = patch.object(svc, name, value)
            replacement.start()
            self.addCleanup(replacement.stop)
        self.settings = {**DEFAULTS, "scenestat": 0}
        self.update_settings()
        self.controller = svc.Controller()
        self.sample = Mock(side_effect=lambda *args, **kwargs: self.reading)
        self.controller.parser.sample = self.sample
        self.addCleanup(self.controller.parser.close)

    def json_rpc(self, wire):
        request = json.loads(wire)
        method, params = request["method"], request["params"]
        if method == "Player.GetProperties":
            self.assertEqual(params, {"playerid": 1, "properties": ["currentvideostream"]})
            result = {"currentvideostream": {"index": self.stream_index, "codec": "hevc",
                                            "width": 3840, "height": 2160}}
        elif method == "Settings.GetSettingValue":
            self.assertEqual(params, {"setting": "videoscreen.guipeakluminance"})
            result = {"value": self.ui_slider}
        else:
            self.fail(f"Unexpected Kodi call on the independent subtitle path: {method} {params}")
        return json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result})

    def update_settings(self, **changes):
        self.settings.update(changes)
        native_values = {"subtitles.hdradaptive" + key: value for key, value in self.settings.items()}
        self.service.SETTINGS = self.service.parse_settings(json.dumps(native_values))

    def test_histogram_recovery_requires_setting_hardware_decoder_and_percentile(self):
        settings = ElementTree.parse(RUNTIME.parent / 'settings/hdrsubtitles.xml')
        toggle = settings.find(".//setting[@id='subtitles.hdradaptiveautohistogram']")
        self.assertEqual(toggle.findtext('default'), 'true')
        svc = self.service
        parser = svc.Parser()
        parser.child = Mock()
        for enabled, decoder, percentile, expected in (
                (True, 'am-h265', True, True), (False, 'am-h265', True, False),
                (True, 'am-h265', False, False), (True, 'ff-hevc', True, False)):
            with self.subTest(enabled=enabled, decoder=decoder, percentile=percentile):
                self.update_settings(autohistogram=enabled)
                response = ['Dolby Vision L1', 12, 0.1, 94]
                if percentile:
                    response.extend([None, None, None, 95])
                with patch.object(svc.xbmc, 'getInfoLabel', return_value=decoder), \
                     patch.object(svc.select, 'select', side_effect=lambda r, w, x, t: (r, w, [])), \
                     patch.object(svc.os, 'write', side_effect=lambda fd, data: len(data)) as write, \
                     patch.object(svc.os, 'read', return_value=json.dumps(response).encode() + b'\n'):
                    parser.sample('dolbyvision', '{}', include_p80=percentile, percentile=95)
                request = json.loads(bytes(write.call_args.args[1]))
                self.assertIs(request['auto_enable'], expected)

    def tick(self, at=None):
        self.now = self.now + 1 if at is None else at
        self.controller.tick()
        status = self.props.get(self.service.STATUS)
        return json.loads(status) if status else {}

    def assert_active(self, status):
        svc = self.service
        self.assertEqual(self.props.get(svc.PGS_ACTIVE), "1")
        self.assertEqual(status["actuator"], "native_subtitle")
        requested = float(self.props[svc.SUBTITLE_WHITE])
        self.assertAlmostEqual(requested, status["subtitle_requested_nits"], places=5)
        self.assertEqual(status["gui_slider"], self.ui_slider)
        return requested

    def assert_released(self):
        for key in (self.service.PGS_ACTIVE, self.service.SUBTITLE_WHITE, self.service.PRESERVE_PQ_PGS):
            self.assertFalse(self.props.get(key), key)

    def test_pq_formats_and_dolby_vision_use_the_native_subtitle_actuator(self):
        svc = self.service
        for kind, output, source in (
                ("hdr10", "HDR10-GAMMA_ST2084", "HDR10 histogram"),
                ("hdr10plus", "HDR10-GAMMA_ST2084", "HDR10+ MaxRGB"),
                ("dolbyvision", "DolbyVision-Std", "Dolby Vision L1")):
            with self.subTest(kind=kind):
                self.kind, self.reading = kind, (source, 20.0, 0.1)
                self.hdmi.write_text(output)
                self.title = f"file:///media/{kind}.mkv"
                status = self.tick()
                self.assert_active(status)
                self.assertEqual((status["input_profile"], status["profile_policy"]), (kind, "regular"))
                self.assertEqual(self.props[svc.PRESERVE_PQ_PGS], "1")

    def test_debug_readout_keeps_the_same_subtitle_target(self):
        svc = self.service
        initial = self.assert_active(self.tick())
        self.update_settings(debug_info=True)
        self.assertEqual(self.assert_active(self.tick()), initial)
        self.assertTrue(self.props[svc.SCENE_INFO])
        self.assertTrue(self.props[svc.BRIGHTNESS_INFO])
        self.update_settings(debug_info=False)
        self.assert_active(self.tick())
        self.assertFalse(self.props.get(svc.SCENE_INFO))
        self.assertFalse(self.props.get(svc.BRIGHTNESS_INFO))

    def test_ineligible_input_output_and_absent_subtitles_release_prior_requests(self):
        for kind, output, subtitles in (("sdr", "HDR10", True), ("hlg", "HDR10", True),
                                        ("hdr10", "SDR", True), ("hdr10", "HDR10", False)):
            with self.subTest(kind=kind, output=output, subtitles=subtitles):
                self.kind, self.subtitles = "hdr10", True
                self.hdmi.write_text("HDR10")
                self.assert_active(self.tick())
                calls = self.sample.call_count
                self.kind, self.subtitles = kind, subtitles
                self.hdmi.write_text(output)
                self.tick()
                self.assert_released()
                self.assertEqual(self.sample.call_count, calls)

    def test_pm4k_http_stream_uses_kodi_subtitles_and_live_native_format_policy(self):
        self.assert_active(self.tick())
        self.update_settings(hdr10pluspolicy=2)
        self.wire = '{"hdr10plus":"AQID"}'
        status = self.tick()
        self.assertEqual((status["input_profile"], status["profile_policy"]), ("hdr10plus", "none"))
        self.assert_released()
        # A metadata gap on the same Plex stream retains its detected HDR10+ policy.
        self.wire = "{}"
        self.assertEqual(self.tick()["profile_policy"], "none")
        self.stream_index = 1
        self.assert_active(self.tick())
        self.subtitles = False  # Plex burned in subtitles or Kodi subtitles were switched off.
        self.tick()
        self.assert_released()

    def test_native_settings_changes_affect_next_frame_without_restarting(self):
        status = self.tick()
        self.assert_active(status)
        self.assertEqual(status["sample_interval_s"], 1.0)
        self.update_settings(sampleintervalms=250, iirweight=85, hdr10policy=1,
                             curvemode=1, curvefloor=12, curveceiling=180)
        status = self.tick()
        self.assert_active(status)
        self.assertEqual((status["curve"], status["floor_nits"], status["ceiling_nits"]),
                         ("Custom", 12, 180))
        self.assertEqual((status["sample_interval_s"], status["iir_weight_pct"]), (0.25, 85))
        self.assertFalse(self.props.get(self.service.PRESERVE_PQ_PGS))
        self.update_settings(adaptiveenabled=False)
        calls = self.sample.call_count
        self.assertEqual(self.tick()["source"], "adaptive off")
        self.assert_released()
        self.assertEqual(self.sample.call_count, calls)
        self.update_settings(adaptiveenabled=True)
        self.assert_active(self.tick())
        self.assertEqual(self.sample.call_count, calls + 1)

    def test_paused_draw_receipt_must_match_request_epoch_value_and_age(self):
        svc = self.service
        requested = self.assert_active(self.tick(at=100.0))
        self.paused = True
        for draw_ms, reported, now, expected in (
                (99950, requested, 100.1, None),
                (100200, requested + 25, 100.3, None),
                (100600, requested, 100.4, None),
                (100750, requested, 101.0, requested),
                (100750, requested, 103.4, None)):
            with self.subTest(draw_ms=draw_ms, reported=reported, now=now):
                self.props[svc.SUBTITLE_DRAW_MS] = str(draw_ms)
                self.props[svc.APPLIED_SUBTITLE_WHITE] = str(reported)
                status = self.tick(at=now)
                self.assertTrue(status["holding"])
                self.assertEqual(self.assert_active(status), requested)
                if expected is None:
                    self.assertIsNone(status["subtitle_applied_nits"])
                else:
                    self.assertAlmostEqual(status["subtitle_applied_nits"], expected, places=5)
                    self.assertAlmostEqual(status["subtitle_draw_age_s"], 0.25, places=2)
        self.assertEqual(self.sample.call_count, 1)

    def test_manual_gui_adjustments_remain_user_owned_playing_paused_and_stopped(self):
        svc = self.service
        self.assert_active(self.tick())
        self.ui_slider = 57
        self.assert_active(self.tick())
        self.paused = True
        before = self.sample.call_count
        for level in (45, 62):
            self.ui_slider = level
            self.props[svc.APPLIED_GUI_WHITE] = "178.5"
            status = self.tick()
            self.assert_active(status)
            self.assertEqual(status["gui_white_nits"], 178.5)
            self.assertTrue(status["holding"])
        self.assertEqual(self.sample.call_count, before)
        self.playing = False
        self.tick()
        self.assert_released()
        self.assertEqual(self.ui_slider, 62)

    def test_missing_worker_samples_release_and_reacquire_with_a_new_receipt_epoch(self):
        svc = self.service
        old = self.assert_active(self.tick(at=100))
        self.reading = ("fixed fallback", None, 0)
        self.tick(at=101)
        self.assert_released()
        self.tick(at=102)
        self.assert_released()
        self.props[svc.APPLIED_SUBTITLE_WHITE] = str(old)
        self.props[svc.SUBTITLE_DRAW_MS] = "100500"
        self.reading = ("HDR10 histogram", 20.0, 0.1)
        recovered = self.tick(at=103)
        self.assert_active(recovered)
        self.assertIsNone(recovered["subtitle_applied_nits"])

    def test_hdr10_seek_holds_last_target_until_next_qualified_sample(self):
        first = self.assert_active(self.tick(at=100))
        self.position += 25
        self.controller.parser.fallback = {'histogram_route': 'qualified', 'reason': 'empty frame'}
        self.reading = ('fixed fallback', None, 0)
        for when in (100.25, 100.50):
            held = self.tick(at=when)
            self.assertTrue(held['holding'])
            self.assertEqual(self.assert_active(held), first)
            self.assertIsNone(held['scene'])
        self.reading = ('HDR10 histogram', 200, 0.1)
        valid = self.tick(at=100.75)
        self.assertFalse(valid['holding'])
        self.assertEqual(valid['scene'], 200)
        self.reading = ('fixed fallback', None, 0)
        self.stream_index += 1
        self.tick(at=101)
        self.assert_released()

    def test_missing_p95_skips_bright_mean_until_fresh_p95(self):
        self.update_settings(scenestat=4, videopercentile=95)
        parser = self.controller.parser
        parser.last_percentile_rank = 95
        parser.last_percentile_source = 'hardware_luma'
        parser.last_percentile_nits = None
        self.tick(at=99.75)
        self.assert_released()
        parser.last_percentile_nits = 35
        first = self.assert_active(self.tick(at=100))
        parser.last_percentile_nits = None
        self.position += 20
        self.reading = ('HDR10 histogram', 200.0, 0.1)
        for when in (100.25, 100.50):
            status = self.tick(at=when)
            self.assertTrue(status['holding'])
            self.assertEqual(self.assert_active(status), first)
            self.assertEqual(self.controller.filter.target_nits, 35)
        parser.last_percentile_nits = 75
        resumed = self.tick(at=100.75)
        self.assertFalse(resumed['holding'])
        self.assertEqual(resumed['driver_nits'], 75)

    def test_missing_renderer_capability_suspends_even_before_first_native_frame(self):
        svc = self.service
        for attempt in range(2):
            with self.subTest(attempt=attempt):
                self.props.pop(svc.SUBTITLE_SUPPORTED)
                self.ui_slider += 7
                status = self.tick()
                self.assertEqual(status["actuator"], "native_unavailable")
                self.assert_released()
                self.props[svc.SUBTITLE_SUPPORTED] = "1"
                self.assert_active(self.tick())


if __name__ == "__main__":
    unittest.main()
