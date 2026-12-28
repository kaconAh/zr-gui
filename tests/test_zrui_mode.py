# SPDX-License-Identifier: GPL-2.0-or-later
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'zrui'))
from ai_control import AIControl, W, H


class SelectorTest(unittest.TestCase):
    def camera(self, initial):
        camera = Mock()
        camera.m.status_dict.return_value = {'mode_selector': initial}
        camera.m.set_selector_mode.side_effect = lambda value: camera.m.status_dict.return_value.update(mode_selector=value)
        camera._frame.return_value = (1, bytes(W*H*3))
        camera.menu_close.side_effect = lambda: AIControl.menu_close(camera)
        camera.press.return_value = {'menu_open': False}
        camera.wait_stable.side_effect = [{'menu_open': True}, {'menu_open': False}, {'menu_open': False}]
        return camera

    @patch.dict('os.environ', ZRUI_PHOTO_CLOSE_HALF='0')
    def test_photo_avoids_af(self):
        camera = self.camera('video')
        state = AIControl.mode(camera, 'photo')
        camera.menu_open.assert_called_once()
        camera.press.assert_called_once_with('menu')
        self.assertTrue(state['via_menu'])
        self.assertEqual(state['mode_selector'], 'photo')

    def test_video_uses_half(self):
        camera = self.camera('photo')
        AIControl.mode(camera, 'video')
        camera.press.assert_called_once_with('half')

    def test_noop(self):
        camera = self.camera('photo')
        self.assertFalse(AIControl.mode(camera, 'photo')['via_menu'])
        camera.menu_open.assert_not_called()
        camera.press.assert_not_called()

    def test_already_closed(self):
        camera = self.camera('video')
        camera.wait_stable.side_effect = [{'menu_open': False}, {'menu_open': False}]
        AIControl.mode(camera, 'photo')
        camera.press.assert_not_called()

    @patch.dict('os.environ', ZRUI_PHOTO_CLOSE_HALF='0')
    @patch('ai_control.time.sleep')
    def test_slow_photo_close_never_half_presses(self, sleep):
        camera = self.camera('photo')
        camera.state.return_value = {'menu_open': True}
        camera.press.side_effect = [{'menu_open': True}]*6 + [{'menu_open': False}]
        camera.wait_stable.side_effect = [{'menu_open': False}]
        self.assertFalse(AIControl.menu_close(camera)['menu_open'])
        self.assertEqual([c.args[0] for c in camera.press.call_args_list], ['menu']*7)

    @patch.dict('os.environ', ZRUI_PHOTO_CLOSE_HALF='0')
    def test_photo_late_menu_exit(self):
        camera = self.camera('photo')
        camera.press.return_value = {'menu_open': True}
        camera.state.return_value = {'menu_open': False}
        camera.wait_stable.side_effect = [{'menu_open': False}]
        self.assertFalse(AIControl.menu_close(camera)['menu_open'])
        camera.press.assert_called_once_with('menu')

    @patch.dict('os.environ', ZRUI_PAUSE_SELECTOR_PDAF='1')
    def test_restore_stats_after_failed_selector(self):
        camera = self.camera('video')
        camera.m.qmp.cmd.return_value = True
        camera.menu_close.side_effect = RuntimeError('menu timeout')
        with self.assertRaisesRegex(RuntimeError, 'menu timeout'):
            AIControl.mode(camera, 'photo')
        calls = camera.m.qmp.cmd.call_args_list
        self.assertEqual([c.args[0] for c in calls], ['qom-get','qom-set','qom-set','qom-get'])
        self.assertEqual([c.args[1]['value'] for c in calls[1:3]], [False, True])

    @patch.dict('os.environ', ZRUI_PAUSE_SELECTOR_PDAF='1')
    def test_disabled_stats_stay_disabled(self):
        camera = self.camera('video')
        camera.m.qmp.cmd.return_value = False
        AIControl.mode(camera, 'photo')
        camera.m.qmp.cmd.assert_called_once()

    @patch.dict('os.environ', ZRUI_PAUSE_SELECTOR_PDAF='1')
    def test_stats_reenabled_before_return(self):
        camera = self.camera('video')
        camera.m.qmp.cmd.return_value = True
        state = AIControl.mode(camera, 'photo')
        self.assertTrue(state['selector_pdaf_paused'])
        self.assertEqual(camera.m.qmp.cmd.call_args_list[-1].args[0], 'qom-get')
        self.assertTrue(camera.m.qmp.cmd.call_args_list[-2].args[1]['value'])


class MenuTabTest(unittest.TestCase):
    tabs = dict(menu_open=True, focus='tabs', tab=1)
    listing = dict(menu_open=True, focus='list', tab=1)
    live = dict(state='running', recording=False, menu_open=False, focus=None, tab=None)

    def camera(self, delayed):
        c = Mock()
        c.menu_open.side_effect = [self.listing, self.tabs]
        c._move.return_value = self.live
        c.await_state.return_value = delayed
        c._need.side_effect = lambda *args: AIControl._need(c,*args)
        return c

    def test_strip_returns_late(self):
        c = self.camera(self.tabs)
        self.assertEqual(AIControl.menu_tab(c,1), self.tabs)
        c.menu_open.assert_called_once()
        c._move.assert_called_once_with('left',self.listing,'focus')

    def test_menu_disappears_at_boot(self):
        c = self.camera(self.live)
        self.assertEqual(AIControl.menu_tab(c,1), self.tabs)
        self.assertEqual(c.menu_open.call_count,2)
        c._move.assert_called_once_with('left',self.listing,'focus')

    def test_no_retry_during_recording(self):
        c = self.camera(dict(self.live,recording=True))
        with self.assertRaises(RuntimeError):
            AIControl.menu_tab(c,1)
        c.menu_open.assert_called_once()
        c._move.assert_called_once()


class EnabledRowTest(unittest.TestCase):
    def check_row(self, bright, caption, rows=(1,), *, stable=True, seq=1, dim_until=0):
        rgb = bytearray(W * H * 3)
        for row in rows:
            start = (144 + 96 * row) * W
            for x in range(180, 1170):
                fill = (148, 129, 46) if x < dim_until else (246, 215, 80)
                rgb[3*(start+x):3*(start+x+1)] = bytes(fill)
            for i, x in enumerate(range(1170, 1190, 2)):
                color = (246, 215, 80) if i < bright else (148, 129, 46)
                rgb[3*(start+x):3*(start+x+1)] = bytes(color)
            rgb[3*(start+600):3*(start+601)] = bytes(caption)
        camera = Mock()
        camera.wait_stable.return_value = {"row": 1, "stable": stable, "frame_seq": 1}
        camera._frame.return_value = (seq, bytes(rgb))
        camera._need.side_effect = lambda *args: AIControl._need(camera, *args)
        return AIControl.expect_enabled(camera)

    def test_separate_focus_buttons_and_full_width_list(self):
        from ai_control import menu_state
        for spans, expected in (
                ([(338, 628), (952, 1242)], False),
                ([(0, 1280)], True),
                ([(0, 568), (744, 1280)], True)):  # 11 dark caption samples
            with self.subTest(spans=spans):
                rgb = bytearray(W * H * 3)
                for x0, x1 in spans:
                    for y in range(310, 380):
                        rgb[3*(W*y+x0):3*(W*y+x1)] = bytes((250, 238, 41)) * (x1-x0)
                data = bytes(rgb)
                state = dict(menu_state(data), stable=True, frame_seq=1)
                self.assertEqual(state["row"], 2)
                camera = Mock()
                camera.wait_stable.return_value = state
                camera._frame.return_value = (1, data)
                camera._need.side_effect = lambda *args: AIControl._need(camera, *args)
                if expected:
                    self.assertIs(AIControl.expect_enabled(camera), state)
                else:
                    with self.assertRaises(RuntimeError):
                        AIControl.expect_enabled(camera)

    def test_reject_timeout_new_frame_and_partial_row(self):
        for args in (dict(stable=False), dict(seq=2), dict(dim_until=1170)):
            with self.subTest(args=args), self.assertRaises(RuntimeError):
                self.check_row(10, (0, 0, 0), **args)

    def test_caption_edge_and_black_glyph(self):
        for caption in ((148, 129, 46), (0, 0, 0)):
            self.assertEqual(self.check_row(10, caption), {"row": 1, "stable": True, "frame_seq": 1})
        self.assertEqual(self.check_row(8, (0, 0, 0)), {"row": 1, "stable": True, "frame_seq": 1})

    def test_reject_dim_missing_ambiguous_or_moved_highlight(self):
        for bright, rows in ((0, (1,)), (7, (1,)), (10, ()), (10, (1, 2)), (10, (2,))):
            with self.subTest(bright=bright, rows=rows), self.assertRaises(RuntimeError):
                self.check_row(bright, (246, 215, 80), rows)


class AudioMenuTest(unittest.TestCase):
    def test_pillarboxed_audio_is_not_my_menu(self):
        from ai_control import menu_state
        for grey in (0,43):
            rgb = bytearray([grey]) * (3*W*H)
            for x in range(52,68):
                pos = (732*W+x)*3
                rgb[pos:pos+3] = bytes([50,247,89])
            state = menu_state(bytes(rgb))
            self.assertEqual(state['menu_open'], grey==43)
            self.assertEqual(state['tab'], 6 if grey else None)

    def test_sky_over_forest_is_not_video_tab(self):
        from ai_control import menu_state
        rgb = bytearray(3*W*H)
        for t, pixel in enumerate([(206,215,221),(144,153,158),(19,43,47),(20,44,48),
                                   (21,45,49),(16,40,44),(69,73,75)]):
            pos = ((60+112*t)*W+52)*3
            rgb[pos:pos+48] = bytes(pixel)*16
        self.assertFalse(menu_state(bytes(rgb))['menu_open'])
