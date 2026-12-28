# SPDX-License-Identifier: GPL-2.0-or-later
"""One named switch for the clocks of a run: ZRUI_TIMING_PROFILE=fast|faithful|stress.

fast      The defaults of every launch without the variable. Nothing is added.
faithful  Exact 24 MHz generic timer, encoder completion in guest time, and the order of work
          of qemu/nikon-timing-model.h (a LUT pass rewrites its picture in place, a busy
          DSP queues). An older QEMU ignores the last part, `unproven` then says so.
stress    faithful plus the deterministic injector of qemu/nikon-timing-fault.h.
          A miss seen here proves that the detector works, not that a camera does it.

No profile claims a measured panel, DSP or sensor latency. A single option always wins over
the profile and is listed in `overrides`. What QEMU was asked for and what it reports back are
kept apart: `requested` comes from the child's own argv and environment, `effective` from QOM."""
import re

NAMES = ("fast", "faithful", "stress")
# Every delay may cross one 33.3 ms scan, none can stall the camera (the model caps at 250 ms).
STRESS = ("dsp_lut_jitter_ns=40000000,scanout_jitter_ns=4000000,"
          "fb_ack_delay_ns=2000000,raw_jitter_ns=4000000")
DEFAULT_SEED = 1
TARGETS = ("none", "before", "at", "after")     # dsp_target of the injector
# Structure and rates: the firmware sets the panel to 59.94 Hz and the sensor to the recording
# rate, and the source does not wait for the pipeline. Latencies stay at the board's defaults: none
# was measured on a camera.
FAITHFUL_MODEL = "dsp_in_place=1,dsp_queue=1,src_free=1,src_hz=mode,lcd_hz=59.94"
# Read back once the monitor answers. Absent ones are reported, never guessed.
TIMER, SCANOUT, LUT, FAULT, SYNC, MODEL, FAULT_TEXT = PROPS = (
    "zr-timer-state", "engine1548-scanout-state", "lut-lifecycle-state", "timing-fault-state",
    "wave5-sync-completion", "timing-model-config", "timing-fault-config")
_PERIOD = {"30": 33333333, "50": 20000000, "60": 16666667}


def resolve(environ) -> dict:
    """The child's added environment and the machine option, from the server's environment."""
    raw = environ.get("ZRUI_TIMING_PROFILE", "").strip()
    name = raw or "fast"
    if name not in NAMES:
        raise ValueError(f"ZRUI_TIMING_PROFILE={raw!r}: expected one of {', '.join(NAMES)}")
    legacy = environ.get("ZRUI_TIMING_FAITHFUL", "0") == "1"
    real = name != "fast"
    overrides, env = [], {}
    if legacy and not real:
        overrides.append("ZRUI_TIMING_FAITHFUL=1")
    exact = environ.get("ZRUI_EXACT_CNTFRQ")
    if exact == "1" or legacy or (real and exact is None):
        env["ZR_EXACT_CNTFRQ"] = "1"
    elif real:
        env["ZR_EXACT_CNTFRQ"] = "0"
    sync = environ.get("ZRUI_WAVE5_SYNC")
    wave5 = "off" if sync == "0" else "on" if sync == "1" or legacy or real else None
    seed = environ.get("ZRUI_TIMING_SEED", "").strip() or str(DEFAULT_SEED)
    if real and not re.fullmatch(r"\d{1,18}", seed):
        raise ValueError(f"ZRUI_TIMING_SEED={seed!r}: expected a decimal number")
    if real and not environ.get("ZR_TIMING_MODEL"):
        env["ZR_TIMING_MODEL"] = f"seed={int(seed)},{FAITHFUL_MODEL}"
    if name == "stress" and not environ.get("ZR_TIMING_FAULT"):
        env["ZR_TIMING_FAULT"] = f"seed={int(seed)},{STRESS}"
    for key in ("ZRUI_EXACT_CNTFRQ", "ZRUI_WAVE5_SYNC", "ZR_TIMING_FAULT", "ZR_TIMING_MODEL", "ZR_TEST_LCD_HZ", "ZR_TEST_RAW_HZ",
                "ZR_LUT_STRICT", "ZRUI_ICOUNT", "ZRUI_MTTCG", "ZRUI_SPEED_LIMIT"):
        if environ.get(key):
            overrides.append(f"{key}={environ[key]}")
    return {"profile": name, "source": "ZRUI_TIMING_PROFILE" if raw else "default",
            "overrides": overrides, "env": env, "wave5_sync": wave5}


def parse_fault(text: str | None) -> dict | None:
    """The injector's key=value string. {} = off, None = QEMU would refuse it (and stay silent)."""
    if not text or text in ("off", "reset", "0"):
        return {}
    out = {}
    for item in re.split(r"[ ,]+", text.strip(" ,")):
        key, sep, value = item.partition("=")
        if key == "dsp_target":                 # the one named value
            if value not in TARGETS:
                return None
            out[key] = value
            continue
        try:
            out[key] = int(value, 0)
        except ValueError:
            return None
        if not sep:
            return None
    if out.get("enabled") == 0:
        return {}
    out.pop("enabled", None)
    return out


def parse_model(text: str) -> dict:
    """key=value text of the timing model in one spelling, so a request can be compared."""
    if not text or text in ("off", "0"):
        return {}
    out = {}
    for item in re.split("[,;]", text):
        key, _, value = item.partition("=")
        if key.endswith("_hz"):
            num, _, den = {"23.976": "24000/1001", "29.97": "30000/1001", "59.94": "60000/1001",
                           "119.88": "120000/1001"}.get(value, value).partition("/")
            value = f"{num}/{den or 1}"
        elif key in ("dsp_start_ns", "dsp_run_ns", "src_latency_ns") and ":" not in value:
            value = f"{value}:{value}"
        out[key] = value
    return out


def requested(plan: dict, argv: list[str], env: dict, flags: dict) -> dict:
    """What this child was really started with."""
    icount = argv[argv.index("-icount") + 1] if "-icount" in argv else None
    return {"exact_cntfrq": str(env.get("ZR_EXACT_CNTFRQ", "")).startswith("1"),
            "wave5_sync": flags.get("wave5-sync-completion"),      # None: the model decides per codec
            "lcd_hz": env.get("ZR_TEST_LCD_HZ") or None, "raw_hz": env.get("ZR_TEST_RAW_HZ") or None,
            "lut_strict": env.get("ZR_LUT_STRICT") == "1",
            "timing_fault": env.get("ZR_TIMING_FAULT") or "off",
            "timing_model": env.get("ZR_TIMING_MODEL") or "off",
            "icount": icount, "mttcg": env.get("ZR_ALLOW_MTTCG") == "1"}


def drift(timer: dict) -> float | None:
    """Error of the guest's timer. QEMU's own drift_ppm is 0 right after the start, when this is read."""
    exact, hz, period = (timer.get(k) for k in ("exact_cntfrq", "cntfrq_hz", "period_ns"))
    if exact is True:
        return 0.0
    if exact is False and hz and period:
        return round((1e9 / (hz * period) - 1) * 1e6, 1)
    return None


def verify(asked: dict, qom: dict) -> dict:
    """Compare with QEMU's own report. Unknown is never called correct."""
    def row(prop):
        value = qom.get(prop)
        return value if isinstance(value, dict) else {}
    timer, scan, lut, fault = row(TIMER), row(SCANOUT), row(LUT), row(FAULT)
    sync, model, text = qom.get(SYNC), qom.get(MODEL), qom.get(FAULT_TEXT)
    if fault and isinstance(text, str):     # the text also has the aimed faults
        fault = {**(parse_fault(text) or {}), **fault}
    effective = {
        "exact_cntfrq": timer.get("exact_cntfrq"), "cntfrq_hz": timer.get("cntfrq_hz"),
        "clock_drift_ppm": drift(timer),
        "wave5_sync": sync if isinstance(sync, bool) else None,
        "scan_period_ns": scan.get("period_ns"), "raw_tick_ns": scan.get("raw_tick_ns"),
        "lut_strict": lut.get("strict"),
        "timing_fault": {k: v for k, v in fault.items() if not k.endswith("_injected")
                         and k not in ("prng_steps", "experimental_timing_injection")} or None,
        "timing_model": model if isinstance(model, str) else None,
    }
    num, _, den = parse_model(effective["timing_model"] or "").get("lcd_hz", "0/1").partition("/")
    if num.isdigit() and int(num):      # the model's panel clock replaces the board's period
        effective["scan_period_ns"] = round(1e9 * int(den) / int(num))
    mismatch, unproven = [], []

    def check(name, want, have):
        if have is None:
            # A default that an old binary does not report needs no proof.
            if want not in (False, None):
                unproven.append(f"timing {name}: {want} requested, this QEMU does not report it")
        elif want is not None and want != have:
            mismatch.append(f"timing {name}: {want} requested, QEMU runs {have}")

    check("exact_cntfrq", asked["exact_cntfrq"], effective["exact_cntfrq"])
    check("lut_strict", asked["lut_strict"], effective["lut_strict"])
    if asked["wave5_sync"] is not None:
        check("wave5_sync", asked["wave5_sync"] == "on", effective["wave5_sync"])
    if asked["lcd_hz"]:
        check("scan_period_ns", _PERIOD.get(asked["lcd_hz"]), effective["scan_period_ns"])
    if asked["raw_hz"]:
        check("raw_tick_ns", _PERIOD.get(asked["raw_hz"]), effective["raw_tick_ns"])
    wanted = parse_model(asked["timing_model"])
    if wanted and effective["timing_model"] is None:
        unproven.append(f"timing model: {asked['timing_model']} requested, this QEMU does not report it")
    elif effective["timing_model"] is not None:
        runs = parse_model(effective["timing_model"])
        if bool(wanted) != bool(runs):
            mismatch.append(f"timing model: {asked['timing_model']} requested, QEMU runs {model}")
        else:
            for key, value in wanted.items():
                check(f"model.{key}", value, runs.get(key))
    want = parse_fault(asked["timing_fault"])
    if want is None:
        mismatch.append(f"timing fault string not understood, QEMU ignores it silently: {asked['timing_fault']}")
    elif want or fault:
        check("fault.enabled", bool(want), fault.get("enabled"))
        if fault.get("enabled"):
            for key, value in want.items():
                have = fault.get(key)
                if key == "dsp_target" and type(have) is int and 0 <= have < len(TARGETS):
                    have = TARGETS[have]
                check(f"fault.{key}", value, have)
    return {"effective": effective, "mismatch": mismatch, "unproven": unproven}
