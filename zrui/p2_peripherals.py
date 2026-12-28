# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in HDMI, USB, and Power/Thermal peripheral controls for zrui.

Separates CONFIRMED interface anchors (C2.00 battery record 0xa03ed1d30,
HDMI setting slots 0xa040a4be0 / 0xa04097538 / 0xa04097518, USB SoC/PHY6
config words, low-power interlock 0xa040bcf85, auto-temp cutout 0x00001db5)
from OPT-IN EXPERIMENTAL state simulation (off by default).

Never derive physical battery runtime, charging current, or thermal limits
from these synthetic controls.
"""
from __future__ import annotations

import json
import time
from typing import Any, Callable

HDMI_VALID_MODES = {0, 2, 3, 4, 5, 6, 7}
USB_VALID_MODES = {"data", "pd", "data_pd"}
POWER_CUTOUT_MODES = {"std", "high"}


def _qom_json(qmp: Any, prop: str) -> dict:
    raw = qmp.cmd("qom-get", {"path": "/machine", "property": prop})
    return json.loads(raw) if isinstance(raw, str) else raw


class P2PeripheralController:
    """Host-side controller for opt-in HDMI, USB, and Power/Thermal QOM models."""

    def __init__(self) -> None:
        self.hdmi_enabled: bool = False
        self.usb_enabled: bool = False
        self.power_enabled: bool = False

    def machine_extra_flags(self) -> str:
        parts: list[str] = []
        if self.hdmi_enabled:
            parts.append("zr-hdmi-model=on")
        if self.usb_enabled:
            parts.append("zr-usb-model=on")
        if self.power_enabled:
            parts.append("zr-power-model=on")
        return ("," + ",".join(parts)) if parts else ""

    def hdmi_command(self, qmp: Any, params: dict, *, rec_active: bool = False) -> dict:
        if "enabled" in params:
            en = bool(params["enabled"])
            self.hdmi_enabled = en
            if qmp is not None:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-model", "value": en})
        if qmp is None:
            return {"enabled": self.hdmi_enabled, "experimental": True}
        qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control",
                            "value": f"rec={1 if rec_active else 0}"})
        if "edid_caps_mask" in params:
            mask = int(params["edid_caps_mask"], 0) if isinstance(params["edid_caps_mask"], str) else int(params["edid_caps_mask"])
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": f"edid={mask:#x}"})
        if "attached" in params:
            cmd = "attach" if bool(params["attached"]) else "detach"
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": cmd})
        if "mode" in params:
            mode = int(params["mode"])
            if mode not in HDMI_VALID_MODES:
                raise ValueError("HDMI mode must be 0 (Auto) or 2..7")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": f"mode={mode}"})
        if "tc_flag" in params:
            tc = 1 if bool(params["tc_flag"]) else 0
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": f"tc={tc}"})
        if "rec_trigger" in params:
            trig = 1 if bool(params["rec_trigger"]) else 0
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": f"trigger={trig}"})
        if params.get("sync"):
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-hdmi-control", "value": "sync"})
        return _qom_json(qmp, "zr-hdmi-state")

    def usb_command(self, qmp: Any, params: dict, *, rec_active: bool = False) -> dict:
        if "enabled" in params:
            en = bool(params["enabled"])
            self.usb_enabled = en
            if qmp is not None:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-model", "value": en})
        if qmp is None:
            return {"enabled": self.usb_enabled, "experimental": True}
        qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control",
                            "value": f"rec={1 if rec_active else 0}"})
        if "usb_pd_pref" in params:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control",
                                "value": f"pd-pref={1 if bool(params['usb_pd_pref']) else 0}"})
        if "busy" in params:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control",
                                "value": f"busy={1 if bool(params['busy']) else 0}"})
        if "card_lock" in params:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control",
                                "value": f"card-lock={1 if bool(params['card_lock']) else 0}"})
        if "attached" in params:
            if bool(params["attached"]):
                mode = str(params.get("mode", "data")).lower()
                if mode not in USB_VALID_MODES:
                    raise ValueError("USB attach mode must be 'data', 'pd', or 'data_pd'")
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control", "value": f"attach:{mode}"})
            else:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-usb-control", "value": "detach"})
        return _qom_json(qmp, "zr-usb-state")

    def power_command(
        self,
        qmp: Any,
        params: dict,
        *,
        rec_active: bool = False,
        card_unwritten: int = 0,
        stop_recording_fn: Callable[[], None] | None = None,
        poll_status_fn: Callable[[], tuple[bool, int]] | None = None,
        flush_timeout_s: float = 10.0,
        poll_interval_s: float = 0.05,
    ) -> dict:
        if "enabled" in params:
            en = bool(params["enabled"])
            self.power_enabled = en
            if qmp is not None:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-model", "value": en})
        if qmp is None:
            return {"enabled": self.power_enabled, "experimental": True}
        qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control",
                            "value": f"rec={1 if rec_active else 0}:{max(0, int(card_unwritten))}"})
        if "interlock_ram_write" in params:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control",
                                "value": f"interlock-ram={1 if bool(params['interlock_ram_write']) else 0}"})
        if "cutout" in params:
            cutout = str(params["cutout"]).lower()
            if cutout not in POWER_CUTOUT_MODES:
                raise ValueError("cutout must be 'std' or 'high'")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control", "value": f"cutout={cutout}"})
        if "external_pd" in params:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control",
                                "value": f"pd={1 if bool(params['external_pd']) else 0}"})
        if "pct" in params:
            pct = int(params["pct"])
            if not 0 <= pct <= 100:
                raise ValueError("pct must be 0..100")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control", "value": f"pct={pct}"})
        if "thermal_step" in params:
            step = int(params["thermal_step"])
            if not 0 <= step <= 3:
                raise ValueError("thermal_step must be 0..3 (discrete synthetic state, not Celsius)")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control", "value": f"thermal={step}"})

        st = _qom_json(qmp, "zr-power-state")
        if (
            params.get("enforce_clean_stop", True)
            and st.get("rec_stop_phase") == "stop_requested"
            and stop_recording_fn is not None
        ):
            stop_recording_fn()
            if poll_status_fn is not None:
                deadline = time.monotonic() + max(0.0, flush_timeout_s)
                while True:
                    still_rec, unw = poll_status_fn()
                    qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control",
                                        "value": f"rec={1 if still_rec else 0}:{max(0, int(unw))}"})
                    st = _qom_json(qmp, "zr-power-state")
                    if st.get("rec_stop_phase") == "clean_complete" or time.monotonic() >= deadline:
                        break
                    if poll_interval_s > 0:
                        time.sleep(poll_interval_s)
        return st
