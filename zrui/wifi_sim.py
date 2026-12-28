#!/usr/bin/env python3
"""Opt-in synthetic Wi-Fi Linux-RPC / STA / Mesh control (ZRUI_WIFI_SIM).

Off by default: when ZRUI_WIFI_SIM is unset or "off", machine_option() returns
an empty string and QEMU argv is unchanged.

Scope boundary:
  - CONFIRMED: MCSO channel-1 AP power-on/start/stop RPC stub (zr-bt-wifi-stub,
    zr-bt-wifi-events, zr-bt-wifi-event-now) and C2.00 RTOS Wifi55 event codes.
  - OPT-IN EXPERIMENTAL: synthetic STA scan / multi-BSSID mesh (2.4/5 GHz) /
    empty scan / scan cancel / auth failure / DHCP lease & failure / repeated
    LV return model (zr-wifi-sim, zr-wifi-sim-state).
  - UNMODELLED: BCM43455 SDIO chip, 802.11 RF/MAC, real WPA crypto, DHCP/IP
    wire traffic.
"""
import json
import os

VALID_PRESETS = ("off", "mesh", "empty", "auth-fail", "dhcp-fail")
VALID_BANDS = ("both", "2g", "5g")


def enabled() -> bool:
    val = os.environ.get("ZRUI_WIFI_SIM", "").strip().lower()
    return val not in ("", "0", "off", "false")


def build_config(preset: str = "mesh", band: str = "both",
                 scan_ms: int | None = None, join_ms: int | None = None,
                 dhcp_ms: int | None = None) -> str:
    preset = (preset or "off").strip().lower()
    if preset not in VALID_PRESETS:
        raise ValueError(f"preset must be one of {VALID_PRESETS}")
    if preset == "off":
        return "off"
    band = (band or "both").strip().lower()
    if band not in VALID_BANDS:
        raise ValueError(f"band must be one of {VALID_BANDS}")
    parts = [f"preset={preset}", f"band={band}"]
    for key, val in (("scan_ms", scan_ms), ("join_ms", join_ms), ("dhcp_ms", dhcp_ms)):
        if val is not None:
            iv = int(val)
            if iv < 0 or iv > 30000:
                raise ValueError(f"{key} must be in 0..30000")
            parts.append(f"{key}={iv}")
    return "/".join(parts)


def machine_option() -> str:
    """Extra -M properties; empty unless ZRUI_WIFI_SIM is set."""
    if not enabled():
        return ""
    raw = os.environ.get("ZRUI_WIFI_SIM", "mesh").strip()
    if raw in VALID_PRESETS:
        cfg = build_config(preset=raw, band=os.environ.get("ZRUI_WIFI_BAND", "both"))
    else:
        cfg = raw.replace(",", "/")
    return f",zr-wifi-sim={cfg}"


class WifiSim:
    def __init__(self, machine):
        self.m = machine

    def _qom(self, prop: str, value: str | None = None):
        m = self.m
        if not m.qmp or m.state not in ("running", "paused"):
            raise RuntimeError("the emulator is not running")
        if value is None:
            return json.loads(m.qmp.cmd("qom-get", {"path": "/machine", "property": prop}))
        return m.qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": value})

    def status(self) -> dict:
        if not self.m.qmp or self.m.state not in ("running", "paused"):
            return {"enabled": False, "model_tier": "experimental-synthetic-rpc"}
        return self._qom("zr-wifi-sim-state")

    def configure(self, preset: str = "mesh", band: str = "both",
                  scan_ms: int | None = None, join_ms: int | None = None,
                  dhcp_ms: int | None = None) -> dict:
        cfg = build_config(preset=preset, band=band, scan_ms=scan_ms,
                           join_ms=join_ms, dhcp_ms=dhcp_ms)
        self._qom("zr-wifi-sim", cfg)
        return self.status()

    def post_rpc_event(self, event: int, param: int = 0) -> dict:
        self._qom("zr-bt-wifi-event-now", f"{int(event)}:{int(param)}")
        return {"posted": True, "event": int(event), "param": int(param)}
