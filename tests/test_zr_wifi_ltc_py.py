# SPDX-License-Identifier: GPL-2.0-or-later
"""Unit tests for opt-in zrui Wi-Fi and LTC synthetic controls."""
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'zrui'))

import ltc_sim  # noqa: E402
import wifi_sim  # noqa: E402


class WifiSimControlTests(unittest.TestCase):
    def test_disabled_by_default(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertFalse(wifi_sim.enabled())
            self.assertEqual(wifi_sim.machine_option(), '')

    def test_opt_in_machine_option_and_validation(self):
        with mock.patch.dict(os.environ, {'ZRUI_WIFI_SIM': 'mesh', 'ZRUI_WIFI_BAND': '5g'}, clear=True):
            self.assertTrue(wifi_sim.enabled())
            self.assertEqual(wifi_sim.machine_option(), ',zr-wifi-sim=preset=mesh/band=5g')
        self.assertEqual(wifi_sim.build_config('off'), 'off')
        self.assertEqual(wifi_sim.build_config('empty', scan_ms=100), 'preset=empty/band=both/scan_ms=100')
        with self.assertRaises(ValueError):
            wifi_sim.build_config('bogus')
        with self.assertRaises(ValueError):
            wifi_sim.build_config('mesh', band='6g')
        with self.assertRaises(ValueError):
            wifi_sim.build_config('mesh', scan_ms=99999)


class LtcSimControlTests(unittest.TestCase):
    def test_disabled_by_default(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertFalse(ltc_sim.enabled())
            self.assertEqual(ltc_sim.machine_option(), '')

    def test_opt_in_machine_option_and_validation(self):
        env = {
            'ZRUI_LTC_SIM': '29.97df',
            'ZRUI_LTC_TC': '01:02:03;04',
            'ZRUI_LTC_DRIFT_PPM': '-50',
            'ZRUI_LTC_CHANNEL': 'both',
        }
        with mock.patch.dict(os.environ, env, clear=True):
            self.assertTrue(ltc_sim.enabled())
            opt = ltc_sim.machine_option()
            self.assertTrue(opt.startswith(',zr-ltc-sim=fps=29.97df;'))
            self.assertIn('tc=01/02/03/04', opt)
            self.assertIn('drift_ppm=-50', opt)
            self.assertNotIn(',', opt[1:])  # must not break QEMU -M comma-separated options
        self.assertEqual(ltc_sim.build_config('off'), 'off')
        with self.assertRaises(ValueError):
            ltc_sim.build_config('50')
        with self.assertRaises(ValueError):
            ltc_sim.build_config('25', tc='bad')
        with self.assertRaises(ValueError):
            ltc_sim.build_config('25', drift_ppm=5000)


if __name__ == '__main__':
    unittest.main()
