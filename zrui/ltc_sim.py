#!/usr/bin/env python3
"""Opt-in synthetic SMPTE 12M-1 LTC audio input control (ZRUI_LTC_SIM).

Off by default: when ZRUI_LTC_SIM is unset or "off", machine_option() returns
an empty string and QEMU argv is unchanged.

Scope boundary:
  - CONFIRMED: SMPTE 12M-1 80-bit biphase-mark waveform encoding and 48 kHz
    stereo PCM input path (zr-audio-sim).
  - OPT-IN EXPERIMENTAL: synthetic LTC audio injection (23.976/24/25/29.97/30,
    drift_ppm, mute/dropout) via zr-ltc-sim / zr-ltc-state.
  - UNMODELLED: vendor DSP core1b LTC demodulator mailbox messages and 3.5 mm
    jack-detect GPIO/ADC state (requires physical camera capture).
"""
import json
import os
import re

VALID_RATES = ("23.976", "24", "25", "29.97", "29.97df", "29.97ndf", "30")
VALID_CHANNELS = ("left", "right", "both")
TC_RE = re.compile(r"^\d{2}:\d{2}:\d{2}[:;.]\d{2}$")


def enabled() -> bool:
    val = os.environ.get("ZRUI_LTC_SIM", "").strip().lower()
    return val not in ("", "0", "off", "false")


def build_config(fps: str = "25", tc: str = "10:00:00:00",
                 drift_ppm: float = 0.0, level_db: float = -12.0,
                 channel: str = "left", mute: bool = False) -> str:
    fps = str(fps).strip().lower()
    if fps == "off":
        return "off"
    if fps not in VALID_RATES:
        raise ValueError(f"fps must be one of {VALID_RATES}")
    if not TC_RE.match(tc):
        raise ValueError("tc must be HH:MM:SS:FF or HH:MM:SS;FF")
    drift = float(drift_ppm)
    if drift < -2000.0 or drift > 2000.0:
        raise ValueError("drift_ppm must be in -2000..2000")
    level = float(level_db)
    if level < -60.0 or level > 0.0:
        raise ValueError("level_db must be in -60..0")
    ch = str(channel).strip().lower()
    if ch not in VALID_CHANNELS:
        raise ValueError(f"channel must be one of {VALID_CHANNELS}")
    tc_safe = tc.replace(":", "/").replace(";", "/")
    return (f"fps={fps};tc={tc_safe};drift_ppm={drift:g};"
            f"level_db={level:g};channel={ch};mute={1 if mute else 0}")


def machine_option() -> str:
    """Extra -M properties; empty unless ZRUI_LTC_SIM is set."""
    if not enabled():
        return ""
    raw = os.environ.get("ZRUI_LTC_SIM", "25").strip()
    if raw in VALID_RATES:
        cfg = build_config(
            fps=raw,
            tc=os.environ.get("ZRUI_LTC_TC", "10:00:00:00"),
            drift_ppm=float(os.environ.get("ZRUI_LTC_DRIFT_PPM", "0")),
            level_db=float(os.environ.get("ZRUI_LTC_LEVEL_DB", "-12")),
            channel=os.environ.get("ZRUI_LTC_CHANNEL", "left"),
            mute=os.environ.get("ZRUI_LTC_MUTE", "0") not in ("", "0", "false", "off"),
        )
    else:
        cfg = raw.replace(",", ";")
    return f",zr-ltc-sim={cfg}"


class LtcSim:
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
            return {"enabled": False, "model_tier": "experimental-synthetic-audio"}
        return self._qom("zr-ltc-state")

    def configure(self, fps: str = "25", tc: str = "10:00:00:00",
                  drift_ppm: float = 0.0, level_db: float = -12.0,
                  channel: str = "left", mute: bool = False) -> dict:
        cfg = build_config(fps=fps, tc=tc, drift_ppm=drift_ppm,
                           level_db=level_db, channel=channel, mute=mute)
        self._qom("zr-ltc-sim", cfg)
        return self.status()
