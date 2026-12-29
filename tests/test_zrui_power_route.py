# SPDX-License-Identifier: GPL-2.0-or-later
"""POST /api/power: the power button without fields, the simulated supply with them."""
import http.client
import json
import os
import sys
import threading
import unittest
from http.server import ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import server  # noqa: E402


class Camera:
    ai = None

    def __init__(self, state="running"):
        self.state, self.calls, self.inputs, self.run_id = state, [], 0, "run"
        self._transition_lock = threading.RLock()
        self.lock = threading.RLock()

    def check_generation(self, body):
        if body.get("run_id") != self.run_id:
            raise server.GenerationChanged("other run")

    def start(self): self.calls.append("start")
    def stop(self): self.calls.append("stop")
    def status_dict(self, **_): return {"state": self.state}
    def set_power(self, body): self.calls.append(("supply", body.get("pct"))); return {}
    def set_wifi(self, body): return {"preset": body["preset"]}
    def set_timecode(self, body): return {"fps": body["fps"]}


class PowerRoute(unittest.TestCase):
    def post(self, camera, path, body):
        srv = ThreadingHTTPServer(("127.0.0.1", 0), server.make_handler(camera))
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            c = http.client.HTTPConnection("127.0.0.1", srv.server_port, timeout=5)
            c.request("POST", path, json.dumps(body), {"Content-Type": "application/json"})
            r = c.getresponse()
            out = r.status, json.loads(r.read())
            c.close()
            return out
        finally:
            srv.shutdown()
            srv.server_close()

    def test_button(self):
        for body in ({}, {"run_id": "run"}):
            on, off = Camera(), Camera("off")
            self.assertEqual(self.post(on, "/api/power", body)[0], 200)
            self.assertEqual(self.post(off, "/api/power", body)[0], 200)
            self.assertEqual((on.calls, off.calls), (["stop"], ["start"]))

    def test_supply_never_switches_the_camera(self):
        for field, value in (("pct", 10), ("external_pd", True), ("enabled", True)):
            camera = Camera()
            self.assertEqual(self.post(camera, "/api/power", {field: value, "run_id": "run"})[0], 200)
            self.assertEqual([c[0] for c in camera.calls], ["supply"], field)

    def test_supply_of_an_old_run_is_refused(self):
        camera = Camera()
        self.assertNotEqual(self.post(camera, "/api/power", {"pct": 10, "run_id": "old"})[0], 200)
        self.assertEqual(camera.calls, [])

    def test_wifi_and_timecode_are_reachable(self):
        self.assertEqual(self.post(Camera(), "/api/wifi", {"preset": "mesh"})[1]["wifi"], {"preset": "mesh"})
        self.assertEqual(self.post(Camera(), "/api/timecode", {"fps": "25"})[1]["timecode"], {"fps": "25"})


class SimulationState(unittest.TestCase):
    def machine(self):
        m = server.ZRNativeMachine.__new__(server.ZRNativeMachine)
        m.qmp, m.state, m.run_id, m.rec_state = None, "running", "a", ""
        m._links = ("", {})
        m.lock, m.temperatures = threading.RLock(), dict(server.TEMPERATURES)
        m.wifi_sim, m.ltc_sim = server.wifi_sim.WifiSim(m), server.ltc_sim.LtcSim(m)
        return m

    def test_settings_for_the_next_start_and_reset_of_cables(self):
        with patch.dict(os.environ):
            os.environ.pop("ZRUI_WIFI_SIM", None)
            os.environ.pop("ZRUI_LTC_SIM", None)
            m = self.machine()
            self.assertEqual(m.simulation_state(), {"hdmi": False, "usb": "none", "external_power": False,
                                                    "temperatures": dict(server.TEMPERATURES),
                                                    "wifi": "off", "timecode": "off"})
            m.set_wifi({"preset": "auth-fail"})
            m.set_timecode({"fps": "29.97"})
            m._link(object(), hdmi=True, usb="pd")
            state = m.simulation_state()
            self.assertEqual((state["wifi"], state["timecode"], state["hdmi"], state["usb"]),
                             ("auth-fail", "29.97", True, "pd"))
            m.run_id = "b"      # restarted: cables gone, signal sources stay
            state = m.simulation_state()
            self.assertEqual((state["wifi"], state["timecode"], state["hdmi"], state["usb"]),
                             ("auth-fail", "29.97", False, "none"))
            m.set_wifi({"preset": "off"})
            m.set_timecode({"fps": "off"})
            self.assertEqual((m.simulation_state()["wifi"], m.simulation_state()["timecode"]), ("off", "off"))
            self.assertRaises(ValueError, m.set_wifi, {"preset": "bogus"})
            self.assertRaises(ValueError, m.set_timecode, {"fps": "26"})


class Temperature(unittest.TestCase):
    machine = SimulationState.machine

    def test_the_sensors_of_a_running_camera(self):
        m, sent = self.machine(), []
        m.qmp = type("Q", (), {"cmd": lambda self, name, args: sent.append(args["value"])})()
        self.assertEqual(m.set_temperature({"sensor": 68, "run_id": "a"})["sensor"], 68.0)
        self.assertEqual(sent, ["45.0000:40.0000:35.0000:68.0000"])
        for bad in ({}, {"sensor": 121}, {"card": -21}, {"card": "hot"}, {"wifi": True},
                    {"wifi": float("nan")}, {"sensor": 20, "card": 300}):
            self.assertRaises(ValueError, m.set_temperature, bad)
        self.assertEqual((m.temperatures["sensor"], len(sent)), (68.0, 1))

    def test_a_failed_change_keeps_the_old_value(self):
        m = self.machine()
        def fail(*_): raise RuntimeError("gone")
        m.qmp = type("Q", (), {"cmd": fail})()
        self.assertRaises(RuntimeError, m.set_temperature, {"sensor": 68})
        self.assertEqual(m.temperatures, server.TEMPERATURES)

    def test_before_the_start(self):
        m = self.machine()
        m.state = "off"
        m.set_temperature({"processor": 60})
        self.assertEqual(m._temperature_value(), "60.0000:40.0000:35.0000:35.0000")


if __name__ == "__main__":
    unittest.main()
