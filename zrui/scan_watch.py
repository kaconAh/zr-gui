# SPDX-License-Identifier: GPL-2.0-or-later
"""Supervision of every LCD scan QEMU composed, independent of the pictures the GUI receives.

The model counts each scan and keeps the last anomalies with their scan number. This reader
polls those numbers. A single bad scan between two polls stays in the counter for ever, so it
is reported even when the GUI shows one picture per second. If the model's bounded event list
was overrun, the number of bad scans is still right and the record says `detail: "lost"`.

HOST_LOSS is a separate kind: QEMU composed a picture that this server never read. It is no
evidence about the camera's picture in either direction, only about ours."""
from collections import deque
import json
from pathlib import Path
import threading
import time

LUT, SCANOUT, TIMER = "lut-lifecycle-state", "engine1548-scanout-state", "zr-timer-state"
BASE_PROPS = (LUT, SCANOUT, TIMER)
# The flight recorder of a newer model (nikon-lut-ring.h): hundreds of kilobytes, so it is read
# only after an incident and stored as it is.
RECORDER_PREFIXES = ("lut-ring", "lut-flight", "lut-recorder", "lut-incident")
RECORDER_AFTER_NS = 1_100_000_000        # its window closes one guest second after the trigger
RECORDER_FILES = 32                      # on disk at most, whatever the run does
LOG_BYTES = 16 << 20                     # of lcd-incidents.jsonl, about 40 minutes of continuous flicker
RECORDER_FIRST = 24                      # these stay: nearest to the cause. The others make room for new ones

# counter: (flag of its event or None, severity, type). A model lacks some or all of them.
# The first group judges the binding of a grid, the second one the picture itself.
KINDS = {
    "lut_confirmed_misses": (1 << 0, "error", None),
    "lut_transition_misses": (1 << 1, "warn", None),
    "lut_wrong_generation_scans": (1 << 2, "error", None),
    "lut_stale_setting_scans": (1 << 3, "error", None),
    "lut_before_dsp_complete_scans": (1 << 4, "error", None),
    "lut_suspected_misses": (1 << 5, "warn", None),
    "lut_neutral_table_scans": (1 << 10, "error", None),
    "flickers": (None, "error", "FLICKER"),
    "persistent_wrongs": (None, "error", "PERSISTENT_WRONG"),
    "switch_flashes": (None, "error", "SWITCH_FLASH"),
    "wrong_settled_scans": (None, "error", None),
    "wrong_transition_scans": (None, "warn", None),
    "double_pass_scans": (None, "error", None),          # the table went over the picture twice
    "older_buffer_scans": (None, "error", "REPEAT_STALE"),
    "producer_stalls": (None, "warn", "PRODUCER_STALL"),
    "stall_loops": (None, "error", "STALL_LOOP"),        # stalls that repeat without an input
    "lcd_frozen": (None, "error", "LCD_FROZEN"),         # LV1 goes on, the LCD keeps its picture
    "lag_growths": (None, "warn", "LUT_LAG"),            # the LUT step falls behind, no wrong picture yet
    "wanted_changes": (None, "info", "INTENTIONAL"),
    "scan_fetch_misses": (None, "info", None),   # ticks whose fetch failed: the old picture stays
}
# These count events that last for many scans, the others count scans.
EVENTS = ("flickers", "persistent_wrongs", "switch_flashes", "producer_stalls", "stall_loops", "lcd_frozen",
          "lag_growths", "wanted_changes")
UNDECIDED = ("verdict_unknown_scans", "verdict_held_scans")
WRONG_SCANS = ("wrong_settled_scans", "wrong_transition_scans")
HOST_LOSS = "HOST_LOSS"


class Delivery:
    """Which scans the server can vouch for. Written by the scanout reader, asked by ScanWatch."""

    def __init__(self, keep: int = 4096):
        self._lock = threading.Lock()
        self._rows: deque = deque(maxlen=keep)   # (first scan, last scan, pictures lost)
        self._changed = self._at = self._composed = 0
        self.lost = 0
        self.aligned = True      # composition n is scan n: false after a restored snapshot

    def note(self, changed: int, at: int, composed: int) -> None:
        """A picture that QEMU changed at composition `at` (0: the producer does not say)."""
        with self._lock:
            missed = changed - self._changed - 1
            if missed > 0:
                self.lost += missed
                # The lost ones lie strictly between the two pictures the server has.
                self._rows.append((self._at + 1, (at or composed) - 1, missed))
            self._changed, self._at = changed, at or composed
            self._composed = max(self._composed, self._at, composed)
            if not at:
                self.aligned = False

    def progress(self, composed: int) -> None:
        """Compositions without a new picture: the newest one was still on the LCD."""
        with self._lock:
            self._composed = max(self._composed, composed)

    def losses(self) -> list[tuple[int, int, int]]:
        with self._lock:
            return list(self._rows)

    def seen(self, first: int | None, last: int | None) -> str:
        """received | host_lost (a picture in or next to these scans was dropped) | unknown."""
        if not first or not last or not self.aligned:
            return "unknown"
        with self._lock:
            if last > self._composed:
                return "unknown"        # the reader is not there yet
            if self._rows and len(self._rows) == self._rows.maxlen and first < self._rows[0][0]:
                return "unknown"
            return "host_lost" if any(a <= last and b >= first for a, b, _ in self._rows) else "received"


def _ints(row) -> dict:
    """Whole numbers of a state, also those of its named groups."""
    if not isinstance(row, dict):
        return {}
    out = {}
    for value in row.values():
        if isinstance(value, dict):
            out.update((k, v) for k, v in value.items() if type(v) is int)
    out.update((k, v) for k, v in row.items() if type(v) is int)
    return out


class ScanWatch:
    def __init__(self, run_id: str = "", path: Path | None = None, *, window_s: float = 10.0, keep: int = 512):
        self.run_id, self.path, self.window_s = run_id, path, window_s
        self.delivery = Delivery()
        self.props: tuple[str, ...] | None = None
        self._lock = threading.RLock()
        self.polling = threading.Lock()          # one reader at a time, samples stay in order
        self.announced = 0                       # newest incident id already printed
        self._incidents: deque[dict] = deque(maxlen=keep)
        self._open: dict[str, dict] = {}         # kind -> run that reached the newest scan
        self._samples: deque[tuple] = deque()    # (guest ns or host-based ns, scans, counters)
        self._peak: dict[str, int] = {}
        self._longest: dict[str, dict] = {}
        self._totals: dict[str, int] = {}        # bad scans per kind over all epochs
        self._last: dict | None = None
        self._cursor = self._ids = 0
        self.recorder: tuple[str, ...] = ()
        self._recorder_due: int | None = None    # guest ns
        self._recorder_first = 0                 # guest ns of the oldest error that waits for a read
        self._recorder_error: int | None = None  # guest ns of the newest error
        self._recorder_files = self._recorder_id = 0
        self._recorder_kept: deque[tuple] = deque()     # (path, windows, further triggers in them)
        self._recorder_seqs: set = set()         # windows of the previous read, still in QEMU without a rearm
        self._recorder_base = 0                  # triggers before this run (restored snapshot)
        self._recorder = {"triggers": 0, "windows": 0, "merged": 0, "without_window": 0, "cut_by_read": 0,
                          "files": 0, "files_removed": 0, "limit": RECORDER_FILES}
        self.restored = False                    # the counters began in an earlier run
        self.baseline: dict | None = None
        self._poll_ms = deque(maxlen=512)
        self._log_bytes = self.log_dropped = 0
        self._host_rows = 0                      # Delivery.lost already recorded
        self.epoch = self.polls = self.failed_polls = 0
        self.error = self.write_error = ""
        self.finished = ""

    # ---- what to read ----

    def select(self, names) -> tuple[str, ...]:
        """Keep the known states this machine really has. An older one simply has fewer."""
        names = set(names)
        self.recorder = tuple(sorted(n for n in names if n.startswith(RECORDER_PREFIXES) and not n.endswith("-config")))
        self.props = tuple(p for p in BASE_PROPS if p in names)
        return self.props

    # ---- input ----

    def failed(self, error: str) -> None:
        """A poll without an answer loses no incident: the next one still sees the counters."""
        with self._lock:
            self.failed_polls += 1
            self.error = error

    def feed(self, qom: dict) -> list[dict]:
        """One QMP sample. Returns the incidents that began or grew in it."""
        life, scan = qom.get(LUT), qom.get(SCANOUT)
        life = life if isinstance(life, dict) else {}
        scan = scan if isinstance(scan, dict) else {}
        with self._lock:
            self.polls += 1
            self.error = ""
            numbers = _ints(life)
            counters = {k: v for k, v in numbers.items() if k in KINDS or k.startswith("lut_")
                        or k.endswith("_transitions") or k == "total_video_scans" or k in UNDECIDED}
            counters.update({k: v for k, v in _ints(scan).items() if k in (
                "ticks", "l0_commits", "preview_requests", "preview_scans", "preview_misses", "sync_anomalies")})
            scans = scan.get("frames") if type(scan.get("frames")) is int else life.get("last_scan", 0)
            if {"ticks", "frames"} <= _ints(scan).keys():
                counters["scan_fetch_misses"] = max(0, scan["ticks"] - scan["frames"])
            timer = qom.get(TIMER)
            guest = timer.get("virtual_ns") if isinstance(timer, dict) else None
            now = guest if type(guest) is int else None
            stamp = now if now is not None else time.monotonic_ns()
            last = self._last
            begin = self.restored and last is None
            if last and (scans < last["scans"] or any(counters.get(k, v) < v for k, v in last["counters"].items()
                                                      if k != "scan_fetch_misses")):
                # Another machine state (a restored snapshot): its counters start a new account.
                self._close_all()
                self.epoch += 1
                # Guest time went back too: an older state was loaded. Else the counters start at zero.
                begin = now is not None and last["virtual_ns"] is not None and now < last["virtual_ns"]
                self._cursor, last = 0, None
                self._samples.clear()
                self._recorder_due = self._recorder_error = None
                self._write({"event": "counter_reset", "epoch": self.epoch, "scan": scans})
            before = last or {"scans": 0, "counters": {}, "virtual_ns": 0 if now is not None else None}
            # QMP reads the states one after another, so the scanout may already be a scan ahead.
            # The counters of a state are matched with the scan number of that same state.
            top = life["last_scan"] if type(life.get("last_scan")) is int else scans
            if top < (last or {}).get("top", 0):
                top = scans             # a DSP reset clears it, the count of scans goes on
            if begin:
                # What the saved machine had counted is no incident of this run.
                self.baseline = {"epoch": self.epoch, "scan": scans, "virtual_ns": now, "counters": dict(counters)}
                self._write({"event": "baseline", **self.baseline})
                self._last = {"scans": scans, "top": top, "counters": counters, "virtual_ns": now, "life": life,
                              "maxima": {}}
                self._cursor = max((e["scan"] for e in life.get("events") or () if isinstance(e, dict)
                                    and type(e.get("scan")) is int), default=0)
                self._samples.append((stamp, scans, counters))
                return []
            ns = (before["virtual_ns"], now)
            span = {"scans": (before.get("top", 0) + 1, top), "ns": ns}
            whole = {"scans": (before["scans"] + 1, scans), "ns": ns}
            # Scans without a verdict do not end a run in the model, so its scans need not be adjacent.
            solid = all(counters.get(k, 0) == before["counters"].get(k, 0) for k in UNDECIDED)
            touched = []
            events = [e for e in life.get("events") or () if isinstance(e, dict)
                      and type(e.get("scan")) is int and type(e.get("flags")) is int]
            fresh = sorted((e for e in events if e["scan"] > self._cursor), key=lambda e: e["scan"])
            for kind, (flag, severity, _) in KINDS.items():
                delta = counters.get(kind, 0) - before["counters"].get(kind, 0)
                hits = [e for e in fresh if flag and e["flags"] & flag]
                wrong = numbers.get("last_wrong_scan", 0)
                if kind in WRONG_SCANS and 0 < delta and span["scans"][0] <= wrong <= top:
                    run = numbers.get("wrong_run", 0) if solid and wrong == top else 0
                    count = max(1, min(delta, run, wrong - span["scans"][0] + 1))
                    hits = [{"scan": n} for n in range(wrong - count + 1, wrong + 1)]
                touched += self._account(kind, severity, delta, hits, whole if kind == "scan_fetch_misses" else span)
            if fresh:
                self._cursor = fresh[-1]["scan"]
            wrong = life.get("last_wrong")
            if isinstance(wrong, dict) and wrong.get("picture"):
                for row in touched:             # what the newest wrong picture was, and why
                    if row["kind"] in KINDS and row["severity"] == "error":
                        row["last_wrong"] = dict(wrong)
            newest = max((r["id"] for r in touched if r["severity"] == "error"), default=0)
            if newest > self._recorder_id:      # a run that only goes on needs no second copy
                self._recorder_id = newest
                self._recorder_error = now or 0
                if self._recorder_due is None:
                    self._recorder_due = (now or 0) + RECORDER_AFTER_NS
                    self._recorder_first = now or 0
                else:                           # wait for this window too, but the store is small
                    self._recorder_due = min((now or 0) + RECORDER_AFTER_NS,
                                             self._recorder_first + 2 * RECORDER_AFTER_NS)
            touched += self._host_loss(scans)
            for kind in [k for k, r in self._open.items() if (r["last_scan"] or 0) < top]:
                self._finish(kind)
            self._last = {"scans": scans, "top": top, "counters": counters, "virtual_ns": now, "life": life,
                          "maxima": {k: v for k, v in numbers.items() if k.endswith("_max") or k.startswith("worst_")}}
            self._window(stamp, scans, counters)
            return [dict(r) for r in touched]

    def _account(self, kind, severity, delta, hits, span) -> list[dict]:
        """Turn `delta` bad scans into runs of consecutive scans."""
        lo, hi = span["scans"]
        delta = max(delta, len(hits))
        if delta <= 0:
            return []
        self._totals[kind] = self._totals.get(kind, 0) + delta
        touched, lost = [], delta - len(hits)
        if lost and hi >= lo and delta >= hi - lo + 1:
            # Every scan of the interval was bad: the run is known although its events are gone.
            hits, lost = [], 0
            touched.append(self._extend(kind, severity, lo, hi, {}, span))
        for e in hits:
            row = self._extend(kind, severity, e["scan"], e["scan"],
                               {k: e[k] for k in ("raw_gen", "lv1_gen", "lut_gen", "dsp_req", "fw_route", "fw_select",
                                                  "applied_select", "slot") if k in e}, span)
            if not touched or touched[-1] is not row:
                touched.append(row)
        if lost:
            row = self._begin(kind, severity, None, None, {}, span)
            row.update(scans=lost, between_scans=[min(lo, hi), hi], detail="lost" if KINDS[kind][0] else "counter")
            self._store(row)
            self._write(row)
            touched.append(row)
        return touched

    def _begin(self, kind, severity, first, last, evidence, span) -> dict:
        self._ids += 1
        return {"id": self._ids, "type": KINDS[kind][2] or "UNCLASSIFIED", "kind": kind, "severity": severity, "epoch": self.epoch,
                "first_scan": first, "last_scan": last, "scans": (last - first + 1) if first else 0,
                "between_virtual_ns": list(span["ns"]), "state": "closed", "first": evidence,
                "source": "counters"}

    def _extend(self, kind, severity, first, last, evidence, span) -> dict:
        row = self._open.get(kind)
        if row and row["last_scan"] + 1 == first:
            row["last_scan"], row["scans"] = last, last - row["first_scan"] + 1
            row["between_virtual_ns"][1] = span["ns"][1]
            self._longer(row)
            return row
        if row:
            self._finish(kind)
        row = self._begin(kind, severity, first, last, evidence, span)
        row["state"] = "open"
        self._open[kind] = row
        self._store(row)
        self._write(row)           # at once: a killed server must not take it along
        return row

    def _store(self, row) -> None:
        self._incidents.append(row)
        self._longer(row)

    def _longer(self, row) -> None:
        if row["first_scan"] and row["scans"] > self._longest.get(row["kind"], {}).get("scans", 0):
            self._longest[row["kind"]] = {k: row[k] for k in ("scans", "first_scan", "last_scan", "id")}

    def _finish(self, kind) -> None:
        row = self._open.pop(kind)
        row["state"] = "closed"
        self._delivered(row)
        self._write(row)

    def _delivered(self, row) -> bool:
        """Settle the question once. The picture reader may still be behind this scan."""
        if "host_delivery" in row or row["kind"] == HOST_LOSS:
            return False
        seen = self.delivery.seen(row.get("first_scan"), row.get("last_scan"))
        if seen != "unknown":
            row["host_delivery"] = seen
        return seen != "unknown"

    def _close_all(self) -> None:
        for kind in list(self._open):
            self._finish(kind)

    def _host_loss(self, scans) -> list[dict]:
        lost = self.delivery.lost
        new = lost - self._host_rows
        if new <= 0:
            return []
        spans = [r for r in self.delivery.losses() if r[1] >= (self._last or {}).get("scans", 0)] or \
            self.delivery.losses()[-1:]
        self._host_rows = lost
        self._totals[HOST_LOSS] = lost
        row = {"id": self._ids + 1, "type": HOST_LOSS, "kind": HOST_LOSS, "severity": "info", "epoch": self.epoch,
               "first_scan": None, "last_scan": None, "pictures": new, "scans": 0, "state": "closed",
               "between_scans": [spans[0][0], spans[-1][1]], "source": "scanout channel"}
        # A slow host loses pictures all the time: one growing record, not thousands.
        prior = self._incidents[-1] if self._incidents else None
        if prior and prior["kind"] == HOST_LOSS and prior["epoch"] == self.epoch:
            prior["pictures"] += new
            prior["between_scans"][1] = max(prior["between_scans"][1], row["between_scans"][1])
            return [prior]
        self._ids += 1
        self._incidents.append(row)
        self._write(row)
        return [row]

    def recorder_due(self, now_only: bool = False) -> tuple[str, ...]:
        """Recorder properties to read now. `now_only`: the run ends, do not wait for the window."""
        with self._lock:
            now = (self._last or {}).get("virtual_ns")
            if (self._recorder_due is None or not (now_only or now is None or now >= self._recorder_due)):
                return ()
            return self.recorder

    def record(self, states: dict) -> None:
        """Keep the raw recorder of the model beside the incident list. Afterwards the caller
        empties its stores (`rearm`), or QEMU keeps the first four windows of the run only."""
        with self._lock:
            now = (self._last or {}).get("virtual_ns")
            error, self._recorder_due = self._recorder_error, None
            if now is not None and error is not None and now < error + RECORDER_AFTER_NS:
                self._recorder_due = self._recorder_first = error + RECORDER_AFTER_NS   # its window is still open
            stats, windows, merged, seqs = self._recorder, 0, 0, set()
            for state in states.values():
                if not isinstance(state, dict):
                    continue
                if type(state.get("incidents_seen")) is int:
                    stats["triggers"] = max(stats["triggers"], state["incidents_seen"] - self._recorder_base)
                for row in state.get("incidents") or ():
                    if isinstance(row, dict):
                        seqs.add(row.get("trigger_seq"))
                        if row.get("trigger_seq") not in self._recorder_seqs:
                            windows += 1
                            merged += row.get("merged") or 0
                            stats["cut_by_read"] += row.get("open") is True
            self._recorder_seqs = seqs
            if self.path is None:
                return
            self._recorder_files += 1
            path = self.path.with_name(f"lut-recorder-{self._recorder_files}.json")
            try:
                path.write_text(json.dumps(states) + "\n", encoding="utf-8")
                stats["windows"] += windows
                stats["merged"] += merged
                stats["files"] += 1
                self._recorder_kept.append((path, windows, merged))
                self._write({"event": "recorder", "file": path.name, "newest_incident": self._ids, "windows": windows})
                if len(self._recorder_kept) > RECORDER_FILES:
                    old, windows, merged = self._recorder_kept[RECORDER_FIRST]
                    del self._recorder_kept[RECORDER_FIRST]
                    old.unlink(missing_ok=True)
                    stats["windows"] -= windows
                    stats["merged"] -= merged
                    stats["files"] -= 1
                    stats["files_removed"] += 1
                    self._write({"event": "recorder_removed", "file": old.name, "windows": windows})
            except OSError as exc:
                self.write_error = str(exc)
            stats["without_window"] = max(0, stats["triggers"] - stats["windows"] - stats["merged"])

    def recorder_base(self, states: dict) -> None:
        """A restored machine brings its recorder along: count from here."""
        with self._lock:
            self._recorder_base = max((s.get("incidents_seen") or 0 for s in states.values()
                                       if isinstance(s, dict)), default=0)

    def rearmed(self) -> None:
        with self._lock:
            self._recorder_seqs = set()

    def took(self, ms: float) -> None:
        with self._lock:
            self._poll_ms.append(ms)

    # ---- output ----

    def _window(self, stamp, scans, counters) -> None:
        self._samples.append((stamp, scans, counters))
        while len(self._samples) > 8192:
            self._samples.popleft()
        for key, value in self._delta(self._baseline())["delta"].items():
            if value > self._peak.get(key, 0):
                self._peak[key] = value

    def _baseline(self):
        """The newest sample at least one window old. None: the window reaches back to the start."""
        limit = self._samples[-1][0] - self.window_s * 1e9
        for sample in reversed(self._samples):
            if sample[0] <= limit:
                return sample
        return None

    def _delta(self, base) -> dict:
        stamp, scans, counters = self._samples[-1]
        if base is None and self.baseline and self.baseline["epoch"] == self.epoch:
            base = (stamp, self.baseline["scan"], self.baseline["counters"])
        t0, s0, c0 = base or (None, 0, {})
        return {"seconds": round((stamp - t0) / 1e9, 3) if t0 is not None else None, "from_scan": s0 + 1,
                "to_scan": scans, "scans": scans - s0, "delta": {k: v - c0.get(k, 0) for k, v in counters.items()}}

    def _write(self, row: dict) -> None:
        if self.path is None:
            return
        line = json.dumps({"time": time.strftime("%Y-%m-%dT%H:%M:%S"), "run_id": self.run_id, **row}) + "\n"
        if self._log_bytes + len(line) > LOG_BYTES and row.get("event") != "end":
            self.log_dropped += 1
            return
        try:
            with self.path.open("a", encoding="utf-8") as f:
                f.write(line)
            self._log_bytes += len(line)
        except OSError as exc:
            self.write_error = str(exc)

    def finish(self, composed: int = 0) -> None:
        """The end of the run. Scans after the last answer are named, not assumed good."""
        with self._lock:
            if self.finished:
                return
            self._close_all()
            for row in self._incidents:
                if self._delivered(row):
                    self._write(row)
            scans = self._last["scans"] if self._last else 0
            tail = max(0, composed - scans) if self.delivery.aligned else None
            self.finished = "ended"
            self._write({"event": "end", "lines_dropped": self.log_dropped, "supervised_scans": scans, "unsupervised_tail_scans": tail,
                         "totals": self._totals, "recorder": dict(self._recorder), "longest_run": self._longest, "host_lost_pictures": self.delivery.lost,
                         "failed_polls": self.failed_polls})

    def report(self, since: int | None = None, *, limit: int = 64) -> dict:
        """`since`: a scan number. The counter delta then starts at the sample before that scan."""
        with self._lock:
            last = self._last
            out = {"schema": 1, "available": bool(last and LUT in (self.props or ()) or last and last["life"]),
                   "run_id": self.run_id, "epoch": self.epoch,
                   "scans": last["scans"] if last else 0, "virtual_ns": last["virtual_ns"] if last else None,
                   "polls": self.polls, "failed_polls": self.failed_polls, "error": self.error,
                   "write_error": self.write_error, "log_dropped": self.log_dropped, "properties": list(self.props or ()),
                   "since_boot": dict(last["counters"]) if last else {}, "bad_scans": dict(self._totals),
                   "window_s": self.window_s, "window": None, "peak_window": dict(self._peak),
                   "info_kinds": [k for k, v in KINDS.items() if v[1] == "info"], "baseline": self.baseline,
                   "recorder": dict(self._recorder) if self.recorder else None,
                   "poll_ms": {"last": round(self._poll_ms[-1], 2), "max": round(max(self._poll_ms), 2),
                               "mean": round(sum(self._poll_ms) / len(self._poll_ms), 2)} if self._poll_ms else None,
                   "model_maxima": dict(last["maxima"]) if last else {},
                   "longest_run": {k: dict(v) for k, v in self._longest.items()},
                   "host_loss": {"pictures": self.delivery.lost, "aligned": self.delivery.aligned}}
            rows = list(self._incidents)
            if self._samples:
                out["window"] = self._delta(self._baseline())
                if since is not None:
                    base = next((s for s in reversed(self._samples) if s[1] <= since), None)
                    out["since"] = dict(self._delta(base), requested_scan=since,
                                        exact=base is not None and base[1] == since)
            if since is not None:
                rows = [r for r in rows if (r.get("last_scan") or (r.get("between_scans") or [0, 0])[1]) > since]
            out["incident_count"] = len(rows)
            out["incidents"] = [dict(r, host_delivery=r.get("host_delivery") or self.delivery.seen(
                r.get("first_scan"), r.get("last_scan"))) for r in rows[-limit:]]
            return out

    def summary(self) -> dict:
        """Small enough for every /api/status."""
        with self._lock:
            # Kinds with a type say most about what the user would have seen.
            camera = [r for r in self._incidents if r["kind"] != HOST_LOSS and r["severity"] != "info"]
            worst = [r for r in camera if r["severity"] == "error"]
            newest = (worst or camera or [None])[-1]
            typed = [r for r in worst if r["type"] != "UNCLASSIFIED"]
            newest = typed[-1] if typed else newest
            return {"scans": self._last["scans"] if self._last else 0, "bad_scans": dict(self._totals),
                    "longest_run": max((v["scans"] for k, v in self._longest.items() if k != HOST_LOSS), default=0),
                    "last_incident": {k: newest[k] for k in ("id", "type", "kind", "severity", "first_scan",
                                                             "last_scan", "scans")} if newest else None,
                    "host_lost_pictures": self.delivery.lost, "failed_polls": self.failed_polls}


class DiagCapture:
    """Opt-in bounded diagnostic capture ring for frame accounting and explicit delivery gaps.

    Disabled by default so normal live-view delivery pays only a single boolean check.
    """

    DEFAULT_MAX_ENTRIES = 512
    DEFAULT_MAX_GAPS = 256
    MAX_ENTRIES_LIMIT = 2048
    MAX_GAPS_LIMIT = 1024
    ENTRY_BYTES_EST = 128
    GAP_BYTES_EST = 96

    def __init__(self, *, enabled: bool = False,
                 max_entries: int = DEFAULT_MAX_ENTRIES,
                 max_gaps: int = DEFAULT_MAX_GAPS):
        self._lock = threading.Lock()
        self.enabled = bool(enabled)
        self.max_entries = max(16, min(int(max_entries), self.MAX_ENTRIES_LIMIT))
        self.max_gaps = max(16, min(int(max_gaps), self.MAX_GAPS_LIMIT))
        self._entries: deque[dict] = deque(maxlen=self.max_entries)
        self._gaps: deque[dict] = deque(maxlen=self.max_gaps)
        self.total_entries = 0
        self.total_gaps = 0
        self.dropped_entries = 0
        self.dropped_gaps = 0

    def reset(self) -> None:
        with self._lock:
            self._entries.clear()
            self._gaps.clear()
            self.total_entries = self.total_gaps = 0
            self.dropped_entries = self.dropped_gaps = 0

    def configure(self, *, enabled: bool | None = None,
                  max_entries: int | None = None,
                  max_gaps: int | None = None,
                  reset: bool = False) -> dict:
        with self._lock:
            if max_entries is not None:
                self.max_entries = max(16, min(int(max_entries), self.MAX_ENTRIES_LIMIT))
                self._entries = deque(self._entries, maxlen=self.max_entries)
            if max_gaps is not None:
                self.max_gaps = max(16, min(int(max_gaps), self.MAX_GAPS_LIMIT))
                self._gaps = deque(self._gaps, maxlen=self.max_gaps)
            if reset:
                self._entries.clear()
                self._gaps.clear()
                self.total_entries = self.total_gaps = 0
                self.dropped_entries = self.dropped_gaps = 0
            if enabled is not None:
                self.enabled = bool(enabled)
            return self._summary_locked()

    def record_frame(self, *, seq: int, composed: int, stage: str,
                     serialized: int = 0, sent: int = 0) -> None:
        if not self.enabled:
            return
        with self._lock:
            if not self.enabled:
                return
            if len(self._entries) == self._entries.maxlen:
                self.dropped_entries += 1
            self.total_entries += 1
            self._entries.append({
                "t": round(time.monotonic(), 6),
                "seq": seq,
                "composed": composed,
                "stage": stage,
                "serialized": serialized,
                "sent": sent,
            })

    def record_gap(self, from_scan: int, to_scan: int, stage: str, *, missed: int = 1) -> None:
        if not self.enabled:
            return
        with self._lock:
            if not self.enabled:
                return
            if len(self._gaps) == self._gaps.maxlen:
                self.dropped_gaps += 1
            self.total_gaps += 1
            a = int(from_scan)
            b = max(a, int(to_scan))
            self._gaps.append({
                "from_scan": a,
                "to_scan": b,
                "stage": stage,
                "missed": max(1, int(missed)),
                "range": [a, b, stage],
                "t": round(time.monotonic(), 6),
            })

    def _summary_locked(self) -> dict:
        approx = len(self._entries) * self.ENTRY_BYTES_EST + len(self._gaps) * self.GAP_BYTES_EST
        cap = self.max_entries * self.ENTRY_BYTES_EST + self.max_gaps * self.GAP_BYTES_EST
        return {
            "enabled": self.enabled,
            "entries": len(self._entries),
            "total_entries": self.total_entries,
            "dropped_entries": self.dropped_entries,
            "gaps": len(self._gaps),
            "total_gaps": self.total_gaps,
            "dropped_gaps": self.dropped_gaps,
            "max_entries": self.max_entries,
            "max_gaps": self.max_gaps,
            "approx_bytes": approx,
            "memory_cap_bytes": cap,
        }

    def summary(self) -> dict:
        with self._lock:
            return self._summary_locked()

    def report(self) -> dict:
        with self._lock:
            return {
                **self._summary_locked(),
                "history": list(self._entries),
                "gap_records": list(self._gaps),
                "gap_triples": [g["range"] for g in self._gaps],
            }
