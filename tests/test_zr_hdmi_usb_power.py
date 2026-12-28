# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic unit tests for P2 HDMI, USB, and Battery/Power/Thermal models.

Covers:
  1. Standalone C state machines (nikon-zr-hdmi.h, nikon-zr-usb.h, nikon-zr-power.h).
  2. zrui/p2_peripherals.py QMP orchestration, validation, and clean REC-stop +
     safe card-flush coordination on critical battery/thermal transitions.
  3. QEMU QOM property & firmware-anchor wiring checks in qemu/ and zrui/server.py.
  4. Explicit skips with minimal missing hardware capture requirements for every
     physical/HW-ONLY layer (never faking a PASS).
"""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "zrui"))
from p2_peripherals import P2PeripheralController  # noqa: E402


class FakeQMP:
    """Minimal deterministic QMP double implementing HDMI/USB/Power QOM state."""

    def __init__(self) -> None:
        self.calls: list[tuple[str, dict]] = []
        self.hdmi = {
            "enabled": False, "experimental": True, "attached": False,
            "edid_caps_mask": 0xAC, "requested_mode": 0, "active_mode": 0,
            "fallback_active": False, "tc_flag": 0, "rec_trigger": 0,
            "recording_active": False, "tmds_transport_modeled": False,
        }
        self.usb = {
            "enabled": False, "experimental": True, "attached": False,
            "mode": "none", "usb_pd_pref": True, "data_active": False,
            "pd_active": False, "conn_busy": False, "dwc3_packets_modeled": False,
        }
        self.power = {
            "enabled": False, "experimental": True, "pct": 87, "external_pd": False,
            "power_level": "normal", "thermal_step": 0, "thermal_cutout_high": False,
            "thermal_level": "normal", "recording_active": False,
            "card_unwritten_bytes": 0, "rec_stop_phase": "none",
            "shutdown_reason": "none", "mcu_family4_decoded": False,
            "thermal_adc_modeled": False, "physical_runtime_valid": False,
            "physical_thermal_valid": False,
        }

    def _recompute_power(self) -> None:
        p = self.power
        if p["external_pd"]:
            p["power_level"] = "normal"
        elif p["pct"] <= 2:
            p["power_level"] = "critical"
        elif p["pct"] <= 15:
            p["power_level"] = "warning"
        else:
            p["power_level"] = "normal"

        step = p["thermal_step"]
        if step == 0:
            p["thermal_level"] = "normal"
        elif not p["thermal_cutout_high"]:
            p["thermal_level"] = "critical" if step >= 2 else "warning"
        else:
            p["thermal_level"] = "critical" if step >= 3 else "warning"

        crit = p["power_level"] == "critical" or p["thermal_level"] == "critical"
        if crit:
            p["shutdown_reason"] = "low_battery" if p["power_level"] == "critical" else "thermal_cutout"
            if p["recording_active"] and p["rec_stop_phase"] == "none":
                p["rec_stop_phase"] = "stop_requested"
        else:
            p["shutdown_reason"] = "none"

        if p["rec_stop_phase"] == "stop_requested" and not p["recording_active"]:
            p["rec_stop_phase"] = "clean_complete" if p["card_unwritten_bytes"] == 0 else "flushing_card"
        elif p["rec_stop_phase"] == "flushing_card" and not p["recording_active"] and p["card_unwritten_bytes"] == 0:
            p["rec_stop_phase"] = "clean_complete"

    def cmd(self, name: str, args: dict):
        self.calls.append((name, dict(args)))
        prop = args["property"]
        if name == "qom-get":
            if prop == "zr-hdmi-state":
                return json.dumps(self.hdmi)
            if prop == "zr-usb-state":
                return json.dumps(self.usb)
            if prop == "zr-power-state":
                return json.dumps(self.power)
            raise KeyError(prop)
        if name == "qom-set":
            val = args["value"]
            if prop == "zr-hdmi-model":
                self.hdmi["enabled"] = bool(val)
            elif prop == "zr-hdmi-control":
                if val == "attach":
                    self.hdmi["attached"] = True
                elif val == "detach":
                    self.hdmi["attached"] = False
                elif val.startswith("mode="):
                    self.hdmi["requested_mode"] = int(val.split("=", 1)[1])
                elif val.startswith("tc="):
                    self.hdmi["tc_flag"] = int(val.split("=", 1)[1])
                elif val.startswith("trigger="):
                    self.hdmi["rec_trigger"] = int(val.split("=", 1)[1])
                elif val.startswith("rec="):
                    self.hdmi["recording_active"] = val.endswith("1")
            elif prop == "zr-usb-model":
                self.usb["enabled"] = bool(val)
            elif prop == "zr-usb-control":
                if val == "detach":
                    self.usb["attached"] = False
                    self.usb["mode"] = "none"
                    self.usb["data_active"] = False
                    self.usb["pd_active"] = False
                    self.usb["conn_busy"] = False
                elif val.startswith("attach:"):
                    m = val.split(":", 1)[1]
                    self.usb["attached"] = True
                    self.usb["mode"] = m
                    self.usb["data_active"] = m in ("data", "data_pd")
                    self.usb["pd_active"] = m in ("pd", "data_pd") and self.usb["usb_pd_pref"]
                    self.usb["conn_busy"] = self.usb["data_active"]
                elif val.startswith("pd-pref="):
                    self.usb["usb_pd_pref"] = val.endswith("1")
            elif prop == "zr-power-model":
                self.power["enabled"] = bool(val)
            elif prop == "zr-power-control":
                if val.startswith("pct="):
                    self.power["pct"] = int(val.split("=", 1)[1])
                elif val.startswith("pd="):
                    self.power["external_pd"] = val.endswith("1")
                elif val.startswith("thermal="):
                    self.power["thermal_step"] = int(val.split("=", 1)[1])
                elif val.startswith("cutout="):
                    self.power["thermal_cutout_high"] = val.endswith("high")
                elif val.startswith("rec="):
                    r_part, u_part = val[4:].split(":", 1)
                    self.power["recording_active"] = (r_part == "1")
                    self.power["card_unwritten_bytes"] = int(u_part)
                self._recompute_power()
            return {}
        raise ValueError(name)


class P2CModelTests(unittest.TestCase):
    def test_c_state_machines(self):
        with tempfile.TemporaryDirectory() as d:
            exe = str(Path(d) / "test_zr_hdmi_usb_power")
            subprocess.run(
                [
                    "cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(ROOT / "tests/test_zr_hdmi_usb_power.c"),
                    "-o", exe,
                ],
                check=True,
            )
            out = subprocess.check_output([exe], text=True)
            self.assertIn("test_zr_hdmi_usb_power: PASS", out)


class P2ZruiControllerTests(unittest.TestCase):
    def test_opt_in_default_off(self):
        ctl = P2PeripheralController()
        self.assertEqual(ctl.machine_extra_flags(), "")
        ctl.hdmi_enabled = True
        ctl.usb_enabled = True
        ctl.power_enabled = True
        self.assertEqual(
            ctl.machine_extra_flags(),
            ",zr-hdmi-model=on,zr-usb-model=on,zr-power-model=on",
        )

    def test_hdmi_and_usb_validation_and_dispatch(self):
        ctl = P2PeripheralController()
        qmp = FakeQMP()

        st = ctl.hdmi_command(qmp, {"enabled": True, "attached": True, "mode": 3, "tc_flag": True})
        self.assertTrue(st["attached"])
        self.assertEqual(st["requested_mode"], 3)
        self.assertEqual(st["tc_flag"], 1)
        self.assertFalse(st["tmds_transport_modeled"])

        with self.assertRaises(ValueError):
            ctl.hdmi_command(qmp, {"mode": 1})

        ust = ctl.usb_command(qmp, {"enabled": True, "attached": True, "mode": "data"})
        self.assertTrue(ust["data_active"])
        self.assertTrue(ust["conn_busy"])
        self.assertFalse(ust["pd_active"])
        self.assertFalse(ust["dwc3_packets_modeled"])

        ust = ctl.usb_command(qmp, {"attached": True, "mode": "pd"})
        self.assertFalse(ust["data_active"])
        self.assertTrue(ust["pd_active"])
        self.assertFalse(ust["conn_busy"])

        with self.assertRaises(ValueError):
            ctl.usb_command(qmp, {"attached": True, "mode": "invalid"})

    def test_power_critical_clean_rec_stop_and_card_flush(self):
        ctl = P2PeripheralController()
        qmp = FakeQMP()
        stop_calls: list[str] = []
        # Poll sequence: still recording -> stopped with 4 MiB unwritten -> flushed (0)
        poll_seq = iter([
            (True, 8 * 1024 * 1024),
            (False, 4 * 1024 * 1024),
            (False, 0),
        ])

        st = ctl.power_command(
            qmp,
            {"enabled": True, "pct": 2},
            rec_active=True,
            card_unwritten=12 * 1024 * 1024,
            stop_recording_fn=lambda: stop_calls.append("stop"),
            poll_status_fn=lambda: next(poll_seq),
            flush_timeout_s=2.0,
            poll_interval_s=0.0,
        )
        self.assertEqual(stop_calls, ["stop"])
        self.assertEqual(st["power_level"], "critical")
        self.assertEqual(st["shutdown_reason"], "low_battery")
        self.assertEqual(st["rec_stop_phase"], "clean_complete")
        self.assertFalse(st["mcu_family4_decoded"])
        self.assertFalse(st["physical_runtime_valid"])

    def test_thermal_cutout_high_vs_std_and_validation(self):
        ctl = P2PeripheralController()
        qmp = FakeQMP()

        st = ctl.power_command(qmp, {"enabled": True, "cutout": "high", "thermal_step": 2})
        self.assertEqual(st["thermal_level"], "warning")

        st = ctl.power_command(qmp, {"cutout": "std", "thermal_step": 2})
        self.assertEqual(st["thermal_level"], "critical")
        self.assertFalse(st["thermal_adc_modeled"])
        self.assertFalse(st["physical_thermal_valid"])

        with self.assertRaises(ValueError):
            ctl.power_command(qmp, {"thermal_step": 4})
        with self.assertRaises(ValueError):
            ctl.power_command(qmp, {"cutout": "extreme"})


class P2SourceAnchorTests(unittest.TestCase):
    def test_qom_properties_and_zrui_routes_present(self):
        lab = (ROOT / "qemu/nikon-z9-lab.c").read_text(errors="replace")
        for prop in (
            "zr-hdmi-model", "zr-hdmi-control", "zr-hdmi-state",
            "zr-usb-model", "zr-usb-control", "zr-usb-state",
            "zr-power-model", "zr-power-control", "zr-power-state",
        ):
            with self.subTest(prop):
                self.assertIn(f'"{prop}"', lab)

        server = (ROOT / "zrui/server.py").read_text(errors="replace")
        for route in ("/api/hdmi", "/api/usb", "/api/power"):
            with self.subTest(route):
                self.assertIn(f'"{route}"', server)


class P2HardwareCaptureSkips(unittest.TestCase):
    """Explicit skips for physical/HW-ONLY layers — never fake a PASS."""

    @unittest.skip(
        "HW CAPTURE MISSING (HDMI physical): requires ZR C2.00 MMIO/IRQ capture of "
        "HDMI transmitter registers, DDC/I2C EDID read transaction, and HPD pin debounce "
        "during attach/detach and mode switch."
    )
    def test_hw_capture_hdmi_tmds_ddc_hpd(self):
        pass

    @unittest.skip(
        "HW CAPTURE MISSING (USB physical): requires ZR C2.00 capture of DWC3 event "
        "ring, PHY6 readiness/status registers beyond static init words, and USB-PD "
        "CC1/CC2 negotiation / VBUS current telemetry."
    )
    def test_hw_capture_usb_dwc3_phy_pd(self):
        pass

    @unittest.skip(
        "HW CAPTURE MISSING (MCU family-4 battery body): requires ZR C2.00 MCU UART/PIO "
        "wire capture of the 112-byte family-4 status frame across normal -> <=15% warning "
        "-> critical low-battery shutdown and USB-PD attach/detach (currently only body[0]=3 "
        "is known; firmware RAM 0xa03ed1d30 is patched directly)."
    )
    def test_hw_capture_mcu_family4_battery_body(self):
        pass

    @unittest.skip(
        "HW CAPTURE MISSING (Thermal ADC / cutout): requires ZR C2.00 thermal sensor ADC "
        "register / MCU thermal warning and cutout wire frame capture under Standard vs High "
        "0x00001db5 setting. Physical thermal limits must never be derived from emulation."
    )
    def test_hw_capture_thermal_adc_cutout(self):
        pass


if __name__ == "__main__":
    unittest.main()
