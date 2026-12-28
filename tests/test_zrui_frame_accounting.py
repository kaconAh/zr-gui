# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic Python + Node/JS tests for P1b 6-counter frame accounting,
opt-in bounded diagnostic capture (?diag=1 / /api/diag/capture), and no-flicker PASS gating."""
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import scan_watch  # noqa: E402
import server  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
APP_JS = REPO_ROOT / "zrui" / "web" / "app.js"


class FakeShm:
    def __init__(self, changed=0, composed=0, published_at=0, skipped=0):
        self.changed = changed
        self.composed = composed
        self.published_at = published_at
        self.skipped = skipped

    def still_current(self):
        return True


class ServerFrameAccountingTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        with patch.dict("os.environ", ZRUI_NOR_SEED="", ZRUI_SD_CARD="0"):
            self.m = server.ZRNativeMachine("qemu", self.root, card_inserted=False)
        self.m.state = "running"
        self.m._begin_scanout(self.root / "run-1")

    def _fetch_frame(self, query: str):
        req = object.__new__(server.make_handler(self.m))
        req.path = "/api/frame" + query
        req.wfile = io.BytesIO()
        req.send_response, req.end_headers = Mock(), Mock()
        headers = {}
        req.send_header = headers.__setitem__
        req.do_GET()
        return req.send_response.call_args.args[0], headers, req.wfile.getvalue()

    def _get_json(self, path: str):
        req = object.__new__(server.make_handler(self.m))
        req.path = path
        req.wfile = io.BytesIO()
        req.send_response, req.end_headers, req.send_header = Mock(), Mock(), Mock()
        req.do_GET()
        return req.send_response.call_args.args[0], json.loads(req.wfile.getvalue().decode("utf-8"))

    def _post_json(self, path: str, body: dict):
        raw = json.dumps(body).encode("utf-8")
        req = object.__new__(server.make_handler(self.m))
        req.path = path
        req.headers = {"Content-Length": str(len(raw))}
        req.rfile = io.BytesIO(raw)
        req.wfile = io.BytesIO()
        req.send_response, req.end_headers, req.send_header = Mock(), Mock(), Mock()
        req.do_POST()
        return req.send_response.call_args.args[0], json.loads(req.wfile.getvalue().decode("utf-8"))

    def test_distinct_monotonic_counters_and_run_reset(self):
        self.m.raw_pipeline_state = {"frames": 50}
        # Publish 4 scans, 3 of which have changed pixels, 1 static repeat.
        self.m._publish_scanout(self.m.run_dir, 2, 1, b"\x01\x02\x03\x04\x05\x06", composed=10)
        self.m._publish_scanout(self.m.run_dir, 2, 1, b"\x01\x02\x03\x04\x05\x06", composed=11)  # identical
        self.m._publish_scanout(self.m.run_dir, 2, 1, b"\x09\x08\x07\x06\x05\x04", composed=12)
        self.m._publish_scanout(self.m.run_dir, 2, 1, b"\x11\x12\x13\x14\x15\x16", composed=13)

        # Client reads only once (skips seq 2).
        code, headers, rgb = self._fetch_frame("?after=0")
        self.assertEqual(code, 200)
        self.assertEqual(len(rgb), 6)
        self.assertEqual(headers["X-Frame-Producer"], "50")
        self.assertEqual(headers["X-Frame-Composed"], "13")
        self.assertEqual(headers["X-Frame-Serialized"], "3")
        self.assertEqual(headers["X-Frame-Sent"], "1")

        fa = self.m._scanout_status()["frame_accounting"]
        self.assertEqual(fa["emulator_producer_frames"], 50)
        self.assertEqual(fa["composed_scans"], 13)
        self.assertEqual(fa["server_serialized_frames"], 3)
        self.assertEqual(fa["server_sent_frames"], 1)

        # New run resets per-run counters cleanly.
        self.m._begin_scanout(self.root / "run-2")
        fa2 = self.m._scanout_status()["frame_accounting"]
        self.assertEqual(fa2["composed_scans"], 0)
        self.assertEqual(fa2["server_serialized_frames"], 0)
        self.assertEqual(fa2["server_sent_frames"], 0)

    def test_opt_in_diag_capture_bounded_ring_and_explicit_gaps(self):
        # Normal mode: disabled by default, zero ring allocations.
        self.assertFalse(self.m.diag_capture.enabled)
        self.m._publish_scanout(self.m.run_dir, 1, 1, b"\x01\x02\x03", composed=1)
        self.assertEqual(self.m.diag_capture.summary()["entries"], 0)
        self.assertEqual(self.m.diag_capture.summary()["approx_bytes"], 0)

        # Enable via API with tight cap to test ring bounding.
        code, cfg = self._post_json("/api/diag/capture", {"enabled": True, "max_entries": 32, "max_gaps": 16})
        self.assertEqual(code, 200)
        self.assertTrue(cfg["enabled"])
        self.assertEqual(cfg["max_entries"], 32)
        self.assertEqual(cfg["max_gaps"], 16)

        # Inject SHM gap (changed jumps 1 -> 4, skipping 2 frames).
        self.m._publish_scanout(self.m.run_dir, 1, 1, b"\x02\x03\x04", composed=2,
                                shm=FakeShm(changed=1, composed=2, published_at=2, skipped=0))
        self.m._publish_scanout(self.m.run_dir, 1, 1, b"\x05\x06\x07", composed=5,
                                shm=FakeShm(changed=4, composed=5, published_at=5, skipped=2))

        # Inject HTTP gap (reader asks after=1 when seq is 3 -> misses seq 2).
        code, headers, _ = self._fetch_frame("?after=1&diag=1")
        self.assertEqual(code, 200)
        self.assertEqual(headers.get("X-Frame-Diag"), "1")
        self.assertEqual(headers.get("X-Frame-Shm-Skipped"), "2")
        self.assertEqual(headers.get("X-Frame-Http-Skipped"), "1")

        code, rep = self._get_json("/api/diag/capture")
        self.assertEqual(code, 200)
        stages = {g["stage"] for g in rep["gap_records"]}
        self.assertIn("shm", stages)
        self.assertIn("http", stages)
        for triple in rep["gap_triples"]:
            self.assertEqual(len(triple), 3)
            self.assertLessEqual(triple[0], triple[1])
            self.assertIn(triple[2], ("shm", "http"))

        # Flood 500 frames and 100 gaps: memory stays strictly bounded by cap!
        for i in range(500):
            self.m.diag_capture.record_frame(seq=10 + i, composed=10 + i, stage="serialized", serialized=i, sent=0)
        for i in range(100):
            self.m.diag_capture.record_gap(100 + i * 2, 101 + i * 2, "http", missed=2)
        summary = self.m.diag_capture.summary()
        self.assertEqual(summary["entries"], 32)
        self.assertEqual(summary["gaps"], 16)
        self.assertLessEqual(summary["approx_bytes"], summary["memory_cap_bytes"])
        self.assertGreater(summary["dropped_entries"], 0)
        self.assertGreater(summary["dropped_gaps"], 0)

    def test_normal_mode_vs_diag_mode_overhead(self):
        # Measure 1000 publications in normal mode vs diag mode.
        t0 = time.perf_counter()
        self.m.diag_capture.configure(enabled=False, reset=True)
        for i in range(1, 1001):
            px = bytes((i & 255, (i >> 8) & 255, 1))
            self.m._publish_scanout(self.m.run_dir, 1, 1, px, composed=i)
        normal_s = time.perf_counter() - t0
        self.assertEqual(self.m.diag_capture.summary()["approx_bytes"], 0)

        self.m._begin_scanout(self.root / "run-diag")
        self.m.diag_capture.configure(enabled=True, reset=True)
        t1 = time.perf_counter()
        for i in range(1, 1001):
            px = bytes((i & 255, (i >> 8) & 255, 2))
            self.m._publish_scanout(self.m.run_dir, 1, 1, px, composed=i)
        diag_s = time.perf_counter() - t1
        s = self.m.diag_capture.summary()
        self.assertLessEqual(s["approx_bytes"], s["memory_cap_bytes"])
        self.assertLess(s["memory_cap_bytes"], 256 * 1024)
        # Both should be fast (< 1s for 1000 frames on host).
        self.assertLess(normal_s, 1.0)
        self.assertLess(diag_s, 1.0)


NODE_HARNESS = r"""
const fs = require("fs");
const vm = require("vm");
const assert = require("assert");

const appSource = fs.readFileSync(process.argv[2], "utf8");

function makeHarness(search, scenarios) {
  const elements = new Map();
  function el(id) {
    if (!elements.has(id)) {
      const classes = new Set();
      elements.set(id, {
        id,
        textContent: "",
        innerHTML: "",
        title: "",
        value: "",
        disabled: false,
        hidden: id === "zoom" || id === "healthBadge",
        width: 2,
        height: 1,
        dataset: {},
        attrs: {},
        className: "",
        classList: {
          add: (c) => classes.add(c),
          remove: (c) => classes.delete(c),
          toggle: (c, v) => (v === undefined ? (classes.has(c) ? classes.delete(c) : classes.add(c)) : (v ? classes.add(c) : classes.delete(c))),
          contains: (c) => classes.has(c),
        },
        setAttribute(k, v) { this.attrs[k] = String(v); },
        getAttribute(k) { return this.attrs[k]; },
        addEventListener() {},
        querySelector() { return { innerHTML: "" }; },
        querySelectorAll() { return []; },
        appendChild() {},
        getContext() {
          return {
            clearRect() {},
            createImageData(w, h) { return { width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }; },
            putImageData() {},
          };
        },
      });
    }
    return elements.get(id);
  }

  let docHidden = false;
  const visListeners = [];
  const rafQueue = [];

  const doc = {
    get hidden() { return docHidden; },
    set hidden(v) { docHidden = !!v; },
    body: el("body"),
    activeElement: null,
    getElementById: el,
    querySelector: () => null,
    querySelectorAll: () => [],
    createElement: (tag) => el("tmp_" + tag + "_" + Math.random()),
    addEventListener(evt, fn) { if (evt === "visibilitychange") visListeners.push(fn); },
  };

  function setHidden(v) {
    docHidden = !!v;
    const copy = visListeners.splice(0, visListeners.length);
    for (const fn of copy) fn();
    // Re-register permanent listeners? Our listener in app.js isn't once, so keep permanent ones!
  }
  const permVisListeners = [];
  doc.addEventListener = (evt, fn, opts) => {
    if (evt === "visibilitychange") {
      if (opts && opts.once) visListeners.push(fn);
      else permVisListeners.push(fn);
    }
  };
  function triggerVisibility(v) {
    docHidden = !!v;
    for (const fn of permVisListeners) fn();
    const copy = visListeners.splice(0, visListeners.length);
    for (const fn of copy) fn();
  }

  class FakeImageData {
    constructor(data, w, h) { this.data = data; this.width = w; this.height = h; }
  }
  class FakeWorker {
    postMessage({ rgb }) {
      const src = new Uint8Array(rgb);
      const rgba = new ArrayBuffer((src.length / 3) * 4);
      const dst = new Uint8ClampedArray(rgba);
      for (let i = 0, j = 0; i < src.length; i += 3, j += 4) {
        dst[j] = src[i]; dst[j + 1] = src[i + 1]; dst[j + 2] = src[i + 2]; dst[j + 3] = 255;
      }
      queueMicrotask(() => { if (this.onmessage) this.onmessage({ data: rgba }); });
    }
    terminate() {}
  }

  const state = scenarios;
  async function fakeFetch(url) {
    if (url.startsWith("/api/status")) {
      const s = state.nextStatus();
      return { ok: true, status: 200, json: async () => s };
    }
    if (url.startsWith("/api/frame")) {
      const f = await state.nextFrame(url);
      if (f.status === 204 || f.status === 409) {
        return { status: f.status, headers: new Map(), body: { cancel: async () => {} } };
      }
      const hdrs = new Map(Object.entries(f.headers));
      return {
        status: 200,
        headers: { get: (k) => hdrs.get(k) ?? null },
        body: { cancel: async () => {} },
        arrayBuffer: async () => f.rgb.buffer.slice(f.rgb.byteOffset, f.rgb.byteOffset + f.rgb.byteLength),
      };
    }
    return { ok: true, status: 200, json: async () => ({ seq: 0, lines: [] }) };
  }

  const ctx = {
    window: null,
    document: doc,
    location: { search, href: "http://127.0.0.1:8765/" + search },
    URLSearchParams,
    AbortController,
    performance: { now: () => Date.now() },
    fetch: fakeFetch,
    Worker: FakeWorker,
    ImageData: FakeImageData,
    setTimeout: (fn, ms) => { if (ms <= 5) queueMicrotask(fn); return 1; },
    clearTimeout: () => {},
    setInterval: () => 1,
    clearInterval: () => {},
    requestAnimationFrame: (fn) => { rafQueue.push(fn); return rafQueue.length; },
    addEventListener: () => {},
    console,
    Uint8Array, Uint8ClampedArray, Uint32Array, ArrayBuffer, Map, Set, Promise, Number, Boolean, String, Math, Error, RegExp, JSON,
  };
  ctx.window = ctx;
  ctx.globalThis = ctx;

  vm.createContext(ctx);
  // Prevent the real app.js bottom startup intervals from blocking; we drive pollStatus & frameLoop deterministically.
  vm.runInContext(appSource, ctx);

  function flushRaf() {
    while (rafQueue.length) {
      const fn = rafQueue.shift();
      fn();
    }
  }

  async function drain(steps = 40) {
    for (let i = 0; i < steps; i++) await new Promise((r) => setImmediate(r));
  }

  return { ctx, el, flushRaf, drain, triggerVisibility };
}

function makeFrame(seq, composed, { boot = "boot-1", run = "run-1", media = "0", ordered = null, producer = 10, serialized = seq, sent = seq, shmSkipped = 0, httpSkipped = 0 } = {}) {
  const rgb = new Uint8Array([seq & 255, 10, 20, 30, 40, 50]);
  const headers = {
    "X-Frame-Boot": boot,
    "X-Frame-Run": run,
    "X-Frame-Media": media,
    "X-Frame-Seq": String(seq),
    "X-Frame-Composed": String(composed),
    "X-Frame-Width": "2",
    "X-Frame-Height": "1",
    "X-Frame-Producer": String(producer),
    "X-Frame-Serialized": String(serialized),
    "X-Frame-Sent": String(sent),
    "X-Frame-Shm-Skipped": String(shmSkipped),
    "X-Frame-Http-Skipped": String(httpSkipped),
  };
  if (ordered !== null) headers["X-Frame-Ordered"] = ordered;
  return { status: 200, headers, rgb };
}

function baseStatus(overrides = {}) {
  return {
    boot_id: "boot-1", run_id: "run-1", media_generation: 0, state: "running",
    seq: 1, width: 2, height: 1, fps: 30, composed_frames: 1, composed_fps: 30,
    rec: "ready", rec_phase: "idle", preview_health: "ok", rec_fault: "", input_ready: true, rec_stop_allowed: false,
    telemetry: { valid: true, error: "" },
    frame_accounting: { emulator_producer_frames: 10, composed_scans: 1, server_serialized_frames: 1, server_sent_frames: 1 },
    scanout: { video_frames: 10 }, mcu: {}, lens: {}, card: {},
    ...overrides,
  };
}

async function runAll() {
  // 1. Clean paced delivery in normal, ordered=1, and lcd=sync modes -> COMPLETE & no_flicker_pass_eligible === true
  for (const search of ["?diag=1", "?ordered=1&diag=1", "?lcd=sync&diag=1"]) {
    let idx = 0;
    const frames = [
      makeFrame(1, 1, { ordered: search.includes("ordered") ? "1" : null }),
      makeFrame(2, 2, { ordered: search.includes("ordered") ? "1" : null }),
      makeFrame(3, 3, { ordered: search.includes("ordered") ? "1" : null }),
    ];
    let gate = null;
    const h = makeHarness(search, {
      nextStatus: () => baseStatus({ seq: 3, composed_frames: 3 }),
      nextFrame: async () => {
        if (idx < frames.length) {
          if (idx > 0) await new Promise((r) => { gate = r; });
          return frames[idx++];
        }
        return new Promise(() => {});
      },
    });
    for (let k = 0; k < frames.length; k++) {
      if (k > 0 && gate) { const g = gate; gate = null; g(); }
      await h.drain(15);
      h.flushRaf();
      await h.drain(5);
    }
    const st = h.ctx.zrLcdStats();
    assert.strictEqual(st.client_received_frames, 3, `mode ${search}: received`);
    assert.strictEqual(st.client_decoded_frames, 3, `mode ${search}: decoded`);
    assert.strictEqual(st.client_painted_frames, 3, `mode ${search}: painted`);
    assert.strictEqual(st.client_raf_refreshes, 3, `mode ${search}: raf`);
    assert.strictEqual(st.has_delivery_gap, false, `mode ${search}: no gap`);
    assert.strictEqual(st.no_flicker_pass_eligible, true, `mode ${search}: pass eligible`);
    assert.strictEqual(st.verdict, "COMPLETE", `mode ${search}: verdict`);
    assert.strictEqual(st.worker, !search.includes("lcd=sync"), `mode ${search}: worker flag`);
  }

  // 1b. Burst faster than rAF: normal mode overwrites canvas before rAF -> INCONCLUSIVE_GAP;
  //     ordered=1 waits for rAF between paints -> COMPLETE with 0 overwrites!
  for (const [search, expectOrdered] of [["?diag=1", false], ["?ordered=1&diag=1", true]]) {
    let idx = 0;
    const frames = [
      makeFrame(1, 1, { ordered: expectOrdered ? "1" : null }),
      makeFrame(2, 2, { ordered: expectOrdered ? "1" : null }),
      makeFrame(3, 3, { ordered: expectOrdered ? "1" : null }),
    ];
    const h = makeHarness(search, {
      nextStatus: () => baseStatus({ seq: 3, composed_frames: 3 }),
      nextFrame: async () => (idx < frames.length ? frames[idx++] : new Promise(() => {})),
    });
    await h.drain(20);
    h.flushRaf();
    await h.drain(20);
    h.flushRaf();
    await h.drain(20);
    h.flushRaf();
    const st = h.ctx.zrLcdStats();
    if (expectOrdered) {
      assert.strictEqual(st.overwritten_before_raf, 0, "ordered=1 must wait for rAF");
      assert.strictEqual(st.client_raf_refreshes, 3);
      assert.strictEqual(st.no_flicker_pass_eligible, true);
    } else {
      assert.ok(st.overwritten_before_raf >= 1, "normal burst overwrites before rAF");
      assert.strictEqual(st.has_delivery_gap, true);
      assert.strictEqual(st.no_flicker_pass_eligible, false);
      assert.strictEqual(st.verdict, "INCONCLUSIVE_GAP");
    }
  }

  // 2. Slow reader (skipped HTTP seq 2..4 + SHM skip) -> INCONCLUSIVE_GAP, no_flicker_pass_eligible === false
  {
    let idx = 0;
    const frames = [
      makeFrame(1, 10, { shmSkipped: 0, httpSkipped: 0 }),
      makeFrame(5, 15, { shmSkipped: 2, httpSkipped: 3 }),
    ];
    const h = makeHarness("?diag=1", {
      nextStatus: () => baseStatus({ seq: 5, composed_frames: 15 }),
      nextFrame: async () => (idx < frames.length ? frames[idx++] : new Promise(() => {})),
    });
    await h.drain(20);
    h.flushRaf();
    await h.drain(20);
    const st = h.ctx.zrLcdStats();
    assert.strictEqual(st.skipped, 3);
    assert.strictEqual(st.server_shm_skipped, 2);
    assert.strictEqual(st.has_delivery_gap, true);
    assert.strictEqual(st.no_flicker_pass_eligible, false);
    assert.strictEqual(st.verdict, "INCONCLUSIVE_GAP");
    assert.ok(st.diag.gap_triples.some((g) => g[2] === "http"), "expected http gap triple");
    assert.ok(st.diag.gap_triples.some((g) => g[2] === "shm"), "expected shm gap triple");
  }

  // 3. Server restart on same port (boot_id/run_id change) -> rejects stale frame, resets counters, increments run_changes
  {
    let statusCalls = 0, idx = 0;
    const frames = [
      makeFrame(1, 1, { boot: "boot-1", run: "run-1" }),
      makeFrame(2, 2, { boot: "boot-2", run: "run-2" }), // mismatched boot/run triggers reject + pollStatus
      makeFrame(1, 1, { boot: "boot-2", run: "run-2" }), // fresh run frame accepted
    ];
    const h = makeHarness("?diag=1", {
      nextStatus: () => {
        statusCalls++;
        if (statusCalls === 1) return baseStatus({ boot_id: "boot-1", run_id: "run-1" });
        return baseStatus({ boot_id: "boot-2", run_id: "run-2" });
      },
      nextFrame: async () => (idx < frames.length ? frames[idx++] : new Promise(() => {})),
    });
    await h.drain(30);
    h.flushRaf();
    await h.drain(30);
    h.flushRaf();
    const st = h.ctx.zrLcdStats();
    assert.strictEqual(st.boot_id, "boot-2");
    assert.strictEqual(st.run_id, "run-2");
    assert.ok(st.run_changes >= 1, "expected run_changes >= 1");
    assert.strictEqual(st.client_painted_frames, 1);
  }

  // 4. Hidden / occluded window return with missed frames -> visibility gap prevents PASS
  {
    let idx = 0;
    let releaseSecond;
    const h = makeHarness("?diag=1", {
      nextStatus: () => baseStatus({ seq: 10, composed_frames: 20 }),
      nextFrame: async () => {
        if (idx === 0) { idx++; return makeFrame(1, 1); }
        if (idx === 1) {
          idx++;
          await new Promise((r) => { releaseSecond = r; });
          return makeFrame(6, 12);
        }
        return new Promise(() => {});
      },
    });
    await h.drain(20);
    h.flushRaf();
    // Simulate macOS window occlusion while camera keeps advancing.
    h.ctx.zrHostOcclusionChanged(true);
    await h.drain(5);
    h.ctx.zrHostOcclusionChanged(false);
    if (releaseSecond) releaseSecond();
    await h.drain(25);
    h.flushRaf();
    const st = h.ctx.zrLcdStats();
    assert.ok(st.visibility_gaps >= 1, "expected visibility_gaps >= 1");
    assert.strictEqual(st.has_delivery_gap, true);
    assert.strictEqual(st.no_flicker_pass_eligible, false);
    assert.strictEqual(st.verdict, "INCONCLUSIVE_GAP");
    assert.ok(st.diag.gap_triples.some((g) => g[2] === "visibility"), "expected visibility gap triple");
  }

  // 5. P0.1 UI surfacing: stuck state 5 shows healthBadge and NEVER disables Stop button!
  {
    const h = makeHarness("", {
      nextStatus: () => baseStatus({
        rec: "fault", rec_phase: "fault", preview_health: "degraded",
        rec_fault: "rec_start_stuck_state5", input_ready: false, rec_stop_allowed: true,
      }),
      nextFrame: async () => new Promise(() => {}),
    });
    await h.drain(15);
    const badge = h.el("healthBadge");
    const recBtn = h.el("recBtn");
    assert.strictEqual(badge.hidden, false);
    assert.strictEqual(badge.textContent, "REC stuck (state 5)");
    assert.ok(badge.className.includes("bad"));
    assert.strictEqual(recBtn.textContent, "Stop (Fault)");
    assert.strictEqual(recBtn.getAttribute("aria-disabled"), "false");
  }

  console.log("JS_HARNESS_OK");
}

runAll().catch((e) => {
  console.error(e);
  process.exit(1);
});
"""


class ClientJSFrameAccountingTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("node"), "node is required for app.js harness tests")
    def test_app_js_frame_accounting_modes_and_gaps(self):
        with tempfile.TemporaryDirectory() as td:
            harness = Path(td) / "harness.js"
            harness.write_text(NODE_HARNESS, encoding="utf-8")
            proc = subprocess.run(
                ["node", str(harness), str(APP_JS)],
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(proc.returncode, 0, f"stdout={proc.stdout}\nstderr={proc.stderr}")
            self.assertIn("JS_HARNESS_OK", proc.stdout)


if __name__ == "__main__":
    unittest.main()
