(() => {
  const $ = (id) => document.getElementById(id);
  const lcd = $("lcd");
  const lcdCtx = lcd.getContext("2d");
  const zoomLcd = $("zoomLcd");
  const zoomCtx = zoomLcd.getContext("2d");
  const lcdOverlay = $("lcdOverlay");

  const esc = (s) => s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");

  let releaseInputs, resetDiagnostics, resetLogs;
  let frameSeq = 0;
  let frameGeneration = 0, frameBoot, frameRun, mediaGeneration, paintedRun, frameRequest;
  const cameraStamp = () => ({ boot_id: frameBoot, run_id: frameRun });
  let frameTransitions = 0;
  let statusIssued = 0, statusApplied = 0, statusPending = 0;
  let wakeFrameLoop, wakeRefresh;
  function releaseRefresh() {
    wakeRefresh?.();
    wakeRefresh = undefined;
  }
  let submitted = 0, refreshes = 0, refreshSeq = 0, refreshPending = false;
  let received = 0, decoded = 0;
  let producerFrames = 0, composedScans = 0, serverSerialized = 0, serverSent = 0;
  let serverShmSkipped = 0, serverHttpSkipped = 0;
  let overwrittenBeforeRaf = 0, visibilityGaps = 0, runChanges = 0;
  let hostOccluded = false, hiddenSinceSeq = null, hiddenSinceComposed = null;
  let skipped = 0, rejected = 0, frameErrors = 0;
  let worker, recycled, fallback;
  const lcdOptions = typeof location === "undefined" ? null : new URLSearchParams(location.search);
  // ?ordered=1 is opt-in. The live view ordinarily requests the newest frame.
  const wantOrdered = lcdOptions?.get("ordered") === "1";
  let ordered = false;
  // ?diag=1 is opt-in bounded diagnostic capture with explicit [from_scan, to_scan, stage] gaps.
  const DIAG_MAX_ENTRIES = 512, DIAG_MAX_GAPS = 256;
  let diagCapture = lcdOptions?.get("diag") === "1";
  let diagHistory = [], diagGaps = [], diagDroppedEntries = 0, diagDroppedGaps = 0;
  const recordDiagEntry = (entry) => {
    if (!diagCapture) return;
    if (diagHistory.length >= DIAG_MAX_ENTRIES) { diagHistory.shift(); diagDroppedEntries++; }
    diagHistory.push(entry);
  };
  const recordDiagGap = (fromScan, toScan, stage, missed = 1) => {
    if (!diagCapture) return;
    if (diagGaps.length >= DIAG_MAX_GAPS) { diagGaps.shift(); diagDroppedGaps++; }
    const a = Number(fromScan) || 0;
    const b = Math.max(a, Number(toScan) || a);
    diagGaps.push({ from_scan: a, to_scan: b, stage, missed: Math.max(1, Number(missed) || 1), range: [a, b, stage] });
  };
  const isTabHidden = () => !!(document.hidden || hostOccluded);
  const noteHidden = () => {
    if (hiddenSinceSeq === null) {
      hiddenSinceSeq = frameSeq;
      hiddenSinceComposed = composedScans;
    }
  };
  document.addEventListener?.("visibilitychange", () => {
    if (document.hidden) noteHidden();
  });
  window.zrHostOcclusionChanged = (occluded) => {
    hostOccluded = !!occluded;
    if (hostOccluded) noteHidden();
    else { wakeFrameLoop?.(); wakeFrameLoop = undefined; }
  };
  window.zrSetDiagCapture = (enabled, { reset = false } = {}) => {
    diagCapture = !!enabled;
    if (reset) { diagHistory = []; diagGaps = []; diagDroppedEntries = diagDroppedGaps = 0; }
    return { enabled: diagCapture, entries: diagHistory.length, gaps: diagGaps.length };
  };
  // ?lcd=sync makes the byte-by-byte reference path available for comparisons.
  let useWorker = typeof Worker === "function" && typeof ImageData === "function" &&
    lcdOptions?.get("lcd") !== "sync";
  window.zrLcdStats = () => {
    const hasGap = skipped > 0 || serverShmSkipped > 0 || serverHttpSkipped > 0 ||
      overwrittenBeforeRaf > 0 || visibilityGaps > 0 || diagGaps.length > 0;
    const verdict = hasGap ? "INCONCLUSIVE_GAP"
      : (frameErrors > 0 || rejected > 0) ? "INCONCLUSIVE_ERROR"
      : submitted === 0 ? "NO_FRAMES" : "COMPLETE";
    const passEligible = !hasGap && frameErrors === 0 && rejected === 0 &&
      submitted > 0 && paintedRun === frameRun;
    return {
      boot_id: frameBoot, run_id: frameRun, seq: frameSeq,
      submitted, refreshes, refresh_seq: refreshSeq, skipped, rejected, errors: frameErrors,
      worker: useWorker, ordered,
      // 6 distinct monotonic frame-accounting counters:
      emulator_producer_frames: producerFrames,
      composed_scans: composedScans,
      server_serialized_frames: serverSerialized,
      server_sent_frames: serverSent,
      client_received_frames: received,
      client_decoded_frames: decoded,
      client_painted_frames: submitted,
      client_raf_refreshes: refreshes,
      // Delivery integrity & gap accounting:
      server_shm_skipped: serverShmSkipped,
      server_http_skipped: serverHttpSkipped,
      overwritten_before_raf: overwrittenBeforeRaf,
      visibility_gaps: visibilityGaps,
      run_changes: runChanges,
      has_delivery_gap: hasGap,
      no_flicker_pass_eligible: passEligible,
      verdict,
      diag: {
        enabled: diagCapture,
        entries: diagHistory.length,
        dropped_entries: diagDroppedEntries,
        gaps: diagGaps.length,
        dropped_gaps: diagDroppedGaps,
        max_entries: DIAG_MAX_ENTRIES,
        max_gaps: DIAG_MAX_GAPS,
        gap_records: diagCapture ? diagGaps.slice() : [],
        gap_triples: diagCapture ? diagGaps.map((g) => g.range) : [],
        history: diagCapture ? diagHistory.slice() : [],
      },
    };
  };
  function invalidateFrames() {
    frameGeneration++;
    frameSeq = 0;
    ordered = false;
    paintedRun = undefined;
    frameRequest?.abort();
    submitted = refreshes = refreshSeq = received = decoded = 0;
    producerFrames = composedScans = serverSerialized = serverSent = 0;
    serverShmSkipped = serverHttpSkipped = overwrittenBeforeRaf = visibilityGaps = 0;
    hiddenSinceSeq = hiddenSinceComposed = null;
    skipped = rejected = frameErrors = composedRate = 0;
    diagHistory = []; diagGaps = []; diagDroppedEntries = diagDroppedGaps = 0;
    refreshPending = false;
    releaseRefresh();
    prevStats = { shown: 0, t: performance.now() };
    if (frameRun !== undefined) resetDiagnostics?.();
    lcdCtx.clearRect?.(0, 0, lcd.width, lcd.height);
    zoomCtx.clearRect?.(0, 0, zoomLcd.width, zoomLcd.height);
  }
  async function changeCamera(path, body) {
    frameTransitions++;
    statusApplied = ++statusIssued;
    invalidateFrames();
    try {
      return await postJSON(path, body);
    } finally {
      frameTransitions--;
    }
  }
  function expandFrame(rgb, w, h, signal) {
    if (!useWorker) {
      if (fallback?.width !== w || fallback.height !== h) fallback = lcdCtx.createImageData(w, h);
      const src = new Uint8Array(rgb), dst = fallback.data;
      for (let i = 0, j = 0; i < src.length; i += 3, j += 4) {
        dst[j] = src[i];
        dst[j + 1] = src[i + 1];
        dst[j + 2] = src[i + 2];
        dst[j + 3] = 255;
      }
      return fallback;
    }
    // Exactly one frame is being requested, converted or submitted. Never
    // queue obsolete work behind a slow worker or a congested main thread.
    return new Promise((resolve, reject) => {
      const cleanup = () => {
        signal.removeEventListener("abort", stop);
        if (worker) worker.onmessage = worker.onerror = worker.onmessageerror = null;
      };
      const stop = (error) => {
        cleanup();
        worker?.terminate();
        worker = undefined;
        if (!signal.aborted) useWorker = false;  // retry the same cursor on the CPU
        reject(error);
      };
      try {
        worker ??= new Worker("/lcd-worker.js");
        worker.onerror = worker.onmessageerror = stop;
        signal.addEventListener("abort", stop, { once: true });
        worker.onmessage = ({ data }) => {
          try {
            const image = new ImageData(new Uint8ClampedArray(data), w, h);
            cleanup();
            resolve(image);
          } catch (e) { stop(e); }
        };
        const rgba = recycled;
        recycled = undefined;
        worker.postMessage({ rgb, rgba }, rgba ? [rgb, rgba] : [rgb]);
      } catch (e) { stop(e); }
    });
  }
  let errSeq = 0;
  let serSeq = 0;
  let errLines = [];
  let tagCounts = new Map();
  let mutedTags = new Set();
  let errFollow = true;
  let conFollow = true;
  let curState = "off";
  let composedRate = 0;
  let lastMcuTotal = 0;
  let prevStats = { shown: 0, t: performance.now() };
  let curW = 1280, curH = 800;
  let cardLedTimer = 0;

  function flashCardLed() {
    const led = $("cardLed");
    if (!led) return;
    led.classList.add("on");
    clearTimeout(cardLedTimer);
    cardLedTimer = window.setTimeout(() => led.classList.remove("on"), 140);
  }

  // Held-key manager (z63ui semantics: pointer/keyboard hold & release, blur clears all,
  // with a 200ms minimum hold so fast mouse/trackpad clicks pass camera debounce)
  const MIN_HOLD_MS = 200;  // video LV samples MCU keys slower than photo LV
  const heldSet = new Set();
  const heldAt = new Map();
  const relTimers = new Map();
  let keyDelivery = Promise.resolve();
  function syncKeys() {
    document.querySelectorAll("[data-key]").forEach((el) => {
      el.classList.toggle("held", heldSet.has(el.dataset.key));
    });
    const shActive = heldSet.has("full") || heldSet.has("half");
    if ($("shutterBtn")) $("shutterBtn").classList.toggle("held", shActive);
    if ($("rearTopShutter")) $("rearTopShutter").classList.toggle("held", shActive);
    if ($("tallyLed")) $("tallyLed").classList.toggle("rec", heldSet.has("movie"));
    // The server queues snapshots in arrival order. Never let a release
    // overtake its press on another HTTP connection.
    const snapshot = { ...cameraStamp(), keys: [...heldSet] };
    keyDelivery = keyDelivery.then(() => postJSON("/api/keys", snapshot))
      .catch((e) => toast(e.message, true));
  }
  function holdKey(k) {
    if (!k) return;
    if (relTimers.has(k)) {
      clearTimeout(relTimers.get(k));
      relTimers.delete(k);
    }
    if (heldSet.has(k)) return;
    heldSet.add(k);
    heldAt.set(k, performance.now());
    syncKeys();
  }
  function releaseKey(k) {
    if (!k || !heldSet.has(k)) return;
    const elapsed = performance.now() - (heldAt.get(k) || 0);
    const remain = MIN_HOLD_MS - elapsed;
    if (remain > 8) {
      if (!relTimers.has(k)) {
        relTimers.set(k, window.setTimeout(() => {
          relTimers.delete(k);
          if (heldSet.delete(k)) {
            heldAt.delete(k);
            syncKeys();
          }
        }, remain));
      }
      return;
    }
    heldSet.delete(k);
    heldAt.delete(k);
    syncKeys();
  }
  function releaseAllKeys() {
    for (const t of relTimers.values()) clearTimeout(t);
    relTimers.clear();
    heldAt.clear();
    if (!heldSet.size) return;
    heldSet.clear();
    syncKeys();
  }

  function toast(msg, isError = false) {
    const el = document.createElement("div");
    el.className = "toast" + (isError ? " error" : "");
    el.textContent = msg;
    $("toasts").appendChild(el);
    const ms = isError ? 8000 : 3200;
    setTimeout(() => el.classList.add("out"), ms);
    setTimeout(() => el.remove(), ms + 500);
  }

  async function postJSON(url, body = {}) {
    const r = await fetch(url, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ ...cameraStamp(), ...body }),
    });
    const data = await r.json();
    if (!r.ok || data.error) throw new Error(data.error || `HTTP ${r.status}`);
    return data;
  }

  // ---- Live scanout long-poll loop ----
  async function frameLoop() {
    while (true) {
      // Hidden tabs do not poll or keep an idle camera alive.
      if (isTabHidden()) {
        noteHidden();
        if (document.hidden) {
          await new Promise((res) => document.addEventListener("visibilitychange", res, { once: true }));
        } else {
          await new Promise((resolve) => { wakeFrameLoop = resolve; });
        }
        continue;
      }
      if (frameTransitions || !frameRun || curState === "off" || (wantOrdered && mediaGeneration % 2)) {
        await new Promise((resolve) => { wakeFrameLoop = resolve; });
        continue;
      }
      const generation = frameGeneration, viaWorker = useWorker;
      frameRequest = new AbortController();
      try {
        const { signal } = frameRequest;
        const extra = new URLSearchParams();
        if (wantOrdered) {
          extra.set("ordered", "1");
          extra.set("boot_id", frameBoot);
          extra.set("run_id", frameRun);
          extra.set("media_generation", String(mediaGeneration));
        }
        if (diagCapture) extra.set("diag", "1");
        const q = extra.toString();
        const r = await fetch(`/api/frame?after=${frameSeq}${q ? "&" + q : ""}`, { cache: "no-store", signal });
        if (r.status === 204) continue;
        if (generation !== frameGeneration || isTabHidden()) {
          await r.body?.cancel();
          continue;
        }
        if (wantOrdered && r.status === 409) {
          rejected++;
          await r.body?.cancel();
          await pollStatus();
          continue;
        }
        if (r.status !== 200) throw new Error(`LCD HTTP ${r.status}`);
        const run = r.headers.get("X-Frame-Run"), boot = r.headers.get("X-Frame-Boot");
        if (run !== frameRun || boot !== frameBoot ||
            (wantOrdered && r.headers.get("X-Frame-Media") !== String(mediaGeneration))) {
          // A server replaced on the same port may reuse a run name and seq.
          rejected++;
          await r.body?.cancel();
          await pollStatus();
          continue;
        }
        const seq = Number(r.headers.get("X-Frame-Seq"));
        const w = Number(r.headers.get("X-Frame-Width"));
        const h = Number(r.headers.get("X-Frame-Height"));
        const composedHdr = Number(r.headers.get("X-Frame-Composed"));
        const producerHdr = Number(r.headers.get("X-Frame-Producer"));
        const serializedHdr = Number(r.headers.get("X-Frame-Serialized"));
        const sentHdr = Number(r.headers.get("X-Frame-Sent"));
        const shmSkipHdr = Number(r.headers.get("X-Frame-Shm-Skipped"));
        const httpSkipHdr = Number(r.headers.get("X-Frame-Http-Skipped"));
        const rgb = await r.arrayBuffer();
        if (generation !== frameGeneration || isTabHidden()) continue;
        if (!Number.isSafeInteger(seq) || seq <= frameSeq ||
            !Number.isSafeInteger(w) || !Number.isSafeInteger(h) || w <= 0 || h <= 0 ||
            rgb.byteLength !== w * h * 3) throw new Error("Malformed LCD frame");
        received++;
        const prevComposed = composedScans;
        if (Number.isFinite(composedHdr) && composedHdr > composedScans) composedScans = composedHdr;
        if (Number.isFinite(producerHdr) && producerHdr > producerFrames) producerFrames = producerHdr;
        if (Number.isFinite(serializedHdr) && serializedHdr > serverSerialized) serverSerialized = serializedHdr;
        if (Number.isFinite(sentHdr) && sentHdr > serverSent) serverSent = sentHdr;
        if (Number.isFinite(shmSkipHdr) && shmSkipHdr > serverShmSkipped) {
          const deltaShm = shmSkipHdr - serverShmSkipped;
          recordDiagGap(prevComposed + 1, Math.max(prevComposed + 1, composedScans - 1), "shm", deltaShm);
          serverShmSkipped = shmSkipHdr;
        }
        if (Number.isFinite(httpSkipHdr) && httpSkipHdr > serverHttpSkipped) {
          serverHttpSkipped = httpSkipHdr;
        }
        const image = await expandFrame(rgb, w, h, signal);
        if (generation !== frameGeneration || isTabHidden()) continue;
        decoded++;
        // Ordered capture may catch up after a stall. Fetch/convert the next
        // frame in parallel, but let the browser sample the previous canvas.
        if (ordered && refreshPending) {
          await new Promise(resolve => { wakeRefresh = resolve; });
          if (generation !== frameGeneration || isTabHidden()) continue;
        }
        if (w !== lcd.width || h !== lcd.height) {
          lcd.width = zoomLcd.width = w;
          lcd.height = zoomLcd.height = h;
        }
        if (refreshPending && frameSeq > refreshSeq) {
          // Previous canvas paint was overwritten before rAF sampled it.
          overwrittenBeforeRaf++;
          recordDiagGap(prevComposed, composedScans, "client_paint", 1);
        }
        lcdCtx.putImageData(image, 0, 0);
        if (hiddenSinceSeq !== null) {
          const missedVis = Math.max(0, seq - hiddenSinceSeq - 1);
          const missedComp = Math.max(0, composedScans - (hiddenSinceComposed || 0) - 1);
          if (missedVis > 0 || missedComp > 0) {
            visibilityGaps++;
            recordDiagGap((hiddenSinceComposed || 0) + 1, Math.max((hiddenSinceComposed || 0) + 1, composedScans - 1), "visibility", Math.max(missedVis, missedComp));
          }
          hiddenSinceSeq = hiddenSinceComposed = null;
        }
        if (frameSeq && seq > frameSeq + 1) {
          const miss = seq - frameSeq - 1;
          skipped += miss;
          recordDiagGap(prevComposed + 1, Math.max(prevComposed + 1, composedScans - 1), "http", miss);
        }
        frameSeq = seq;
        ordered = wantOrdered && r.headers.get("X-Frame-Ordered") === "1";
        submitted++;
        recordDiagEntry({
          t: performance.now(), seq, composed: composedScans,
          producer: producerFrames, serialized: serverSerialized, sent: serverSent,
          received, decoded, painted: submitted, refreshes,
        });
        curW = w; curH = h;
        paintedRun = run;
        lcdOverlay.classList.add("hidden");
        // Writes to the canvas can outpace browser refreshes. Sample the last
        // submitted sequence once per animation frame, separately from writes.
        if (!refreshPending && window.requestAnimationFrame) {
          refreshPending = true;
          window.requestAnimationFrame(() => {
            if (generation !== frameGeneration) return;
            refreshPending = false;
            if (!isTabHidden()) {
              refreshes++;
              refreshSeq = frameSeq;
            }
            releaseRefresh();
          });
        }
        if (!$("zoom").hidden) zoomCtx.putImageData(image, 0, 0);
        if (useWorker) recycled = image.data.buffer;
      } catch {
        if (generation === frameGeneration) {
          frameErrors++;
          if (viaWorker && !useWorker) continue;
          await new Promise((res) => setTimeout(res, 400));
        }
      } finally {
        frameRequest = null;
      }
    }
  }

  // ---- FPS counter (LCD compositions and successful canvas writes) ----
  setInterval(() => {
    const now = performance.now();
    const dt = Math.max(0.001, (now - prevStats.t) / 1000);
    const shownRate = (submitted - prevStats.shown) / dt;
    prevStats = { shown: submitted, t: now };
    $("fps").textContent =
      curState === "off"
        ? ""
        : `${frameSeq ? `${curW}×${curH}` : "No picture"} · ${composedRate.toFixed(0)} drawn/s · ${Math.max(0, shownRate).toFixed(0)} canvas/s`;
  }, 1000);

  // ---- Status & telemetry polling ----
  const STATES = { off: "Off", starting: "Starting…", running: "Running", paused: "Paused", stopped: "Stopped" };
  // A new QEMU build can take a minute to start: show that the wait goes on.
  const startingText = (s) => s.state === "starting" && s.uptime_s >= 1 ? `Starting… ${Math.round(s.uptime_s)} s` : "Starting…";
  let setupBusy = false;
  async function pollStatus() {
    if (frameTransitions) return;
    const request = ++statusIssued, requestedSeq = frameSeq;
    statusPending++;
    try {
      const r = await fetch("/api/status", { cache: "no-store" });
      if (r.ok === false) throw new Error(`Camera status HTTP ${r.status}`);
      const s = await r.json();
      // Status requests from a control and the interval can finish out of order.
      if (request < statusApplied || frameTransitions) return;
      statusApplied = request;
      const restarted = frameBoot !== s.boot_id || frameRun !== s.run_id ||
        (s.seq < frameSeq && s.seq < requestedSeq);
      if (restarted && frameRun !== undefined) {
        runChanges++;
        resetLogs?.();
      }
      if (restarted || (wantOrdered && mediaGeneration !== s.media_generation) ||
          (s.state === "off" && curState !== "off")) invalidateFrames();
      else if (mediaGeneration !== s.media_generation) resetDiagnostics?.();
      if (curState === "running" && (restarted || s.state !== "running")) releaseInputs?.();
      frameBoot = s.boot_id;
      frameRun = s.run_id;
      mediaGeneration = s.media_generation;
      curState = s.state;
      const fa = s.frame_accounting || {};
      if (Number.isFinite(fa.emulator_producer_frames) && fa.emulator_producer_frames > producerFrames) {
        producerFrames = fa.emulator_producer_frames;
      }
      if (Number.isFinite(fa.composed_scans) && fa.composed_scans > composedScans) {
        composedScans = fa.composed_scans;
      }
      if (Number.isFinite(fa.server_serialized_frames) && fa.server_serialized_frames > serverSerialized) {
        serverSerialized = fa.server_serialized_frames;
      }
      if (Number.isFinite(fa.server_sent_frames) && fa.server_sent_frames > serverSent) {
        serverSent = fa.server_sent_frames;
      }
      wakeFrameLoop?.();
      wakeFrameLoop = undefined;
      if (window.zrSyncHw) window.zrSyncHw(s); window.zrSyncSimulation(s);
      const bootSetup = ["waiting for boot", "running"].includes(s.preset?.state);
      const fault = s.firmware_fault || s.graphics_fault || s.encoder_fault;
      const busy = s.state === "running" && !fault && (setupBusy || bootSetup);
      $("state").textContent = s.firmware_fault ? "Firmware error" : fault ? "Emulator error" : busy ? "Setting up…" : s.state === "starting" ? startingText(s) : STATES[s.state] || s.state;
      $("pill").className = "pill " + (fault ? "stopped" : busy ? "starting" : s.state);
      const stale = s.state === "running" && s.telemetry && !s.telemetry.valid;
      const badge = $("healthBadge");
      if (badge) {
        let bText = "", bCls = "";
        if (s.state === "running") {
          if (s.rec_fault === "rec_start_stuck_state5") { bText = "REC stuck (state 5)"; bCls = "bad"; }
          else if (s.rec_fault === "shoot_transition_stuck") { bText = "Live view stuck"; bCls = "bad"; }
          else if (s.preview_health === "frozen") { bText = "Preview frozen"; bCls = "bad"; }
          else if (s.rec_phase === "fault" || s.rec_fault) { bText = `REC fault: ${s.rec_fault || "error"}`; bCls = "bad"; }
          else if (s.preview_health === "degraded") { bText = "Preview degraded"; bCls = "warn"; }
          else if (s.rec_phase === "starting") { bText = "REC starting…"; bCls = "warn"; }
        }
        badge.hidden = !bText;
        badge.textContent = bText;
        badge.className = "health-badge" + (bCls ? " " + bCls : "");
        badge.title = s.rec_fault ? `rec_phase=${s.rec_phase || "?"} preview=${s.preview_health || "?"} fault=${s.rec_fault}` : "";
      }
      $("detail").textContent = fault ? "Restart the camera." : (s.card && s.card.problem) ||
        (stale && s.telemetry.error) || (s.rec_fault ? `Health: ${s.rec_fault}` : "") || s.detail || "";
      $("detail").title = fault || s.rec_fault || s.detail || "";
      syncSetup(s, busy);
      // aria-disabled, not disabled: a button disabled while held would never be released.
      // CRITICAL: Fault or starting state must never block stopping an active recording.
      const recPhase = s.rec_phase || s.rec || "";
      const canStop = Boolean(s.rec_stop_allowed || ["recording", "starting", "stopping", "fault"].includes(recPhase));
      $("recBtn").textContent = recPhase === "fault" && canStop
        ? "Stop (Fault)"
        : ({ starting: "Starting…", recording: "Stop", stopping: "Stopping…" }[recPhase] || "Record");
      $("recBtn").setAttribute("aria-disabled", String(!canStop && (s.rec === "wait" || s.preview_health === "frozen")));
      const recovery = $("recoverLens");
      if (recovery) {
        recovery.hidden = s.firmware_fault !== "DSPS1" || s.recovery_lens;
        recovery.dataset.runId = s.run_id;
      }
      const on = ["running", "starting", "paused"].includes(s.state);
      $("power").textContent = on ? "Power off" : "Power on";
      $("power").classList.toggle("primary", !on);
      $("pause").textContent = s.state === "paused" ? "Resume" : "Pause";
      $("pause").disabled = !["running", "paused"].includes(s.state);
      $("restart").disabled = !on;
      $("shot").disabled = s.seq === 0;

      const sc = s.scanout || {};
      const mcu = s.mcu || {};
      composedRate = s.composed_fps ?? 0;
      const mcuTotal = (mcu.tx_frames ?? 0) + (mcu.rx_frames ?? 0);
      if (mcuTotal !== lastMcuTotal) {
        lastMcuTotal = mcuTotal;
        flashCardLed();
      }
      $("mFrames").textContent = String(s.composed_frames ?? sc.frames ?? 0);
      $("mVideo").textContent = String(sc.video_frames ?? 0);
      $("mMcu").textContent = `${mcu.tx_frames ?? 0}/${mcu.rx_frames ?? 0}`;
      $("mUptime").textContent = `${Math.round(s.uptime_s || 0)} s`;

      const scene = $("sceneType");
      if (scene && !scene.disabled && document.activeElement !== scene) {
        scene.value = ["mountains", "fixture"].includes(s.scene) ? s.scene : "custom";
      }
      // Sync Lens & CFexpress Card hardware pills
      const ln = s.lens || {};
      const cd = s.card || {};
      $("lensLabel").textContent = ln.attached ? (s.focus ? "AF 70-300mm" : "10-1000mm f/1") : "None";
      $("lensToggle").textContent = ln.attached ? "Detach" : "Attach";
      $("lensToggle").dataset.on = ln.attached ? "1" : "";
      syncFocus(s.focus, !!ln.attached);
      $("cardLabel").textContent = cd.inserted ? (cd.size_mib ? `${Math.round(cd.size_mib / 1024)} GB` : "Inserted") : "None";
      $("cardToggle").textContent = cd.inserted ? "Eject" : "Insert";
      $("cardToggle").dataset.on = cd.inserted ? "1" : "";

      // Sync Photo / Video switch
      const mode = s.mode_selector || "photo";
      if ($("pvSlider")) $("pvSlider").dataset.mode = mode;

      if (s.state === "off") {
        lcdOverlay.textContent = "Camera is off";
        lcdOverlay.classList.remove("hidden");
      } else if (paintedRun !== frameRun) {
        // The sequence spans restarts. Wait for this run's first painted frame.
        lcdOverlay.textContent = s.state === "stopped" ? "Stopped" : startingText(s);
        lcdOverlay.classList.remove("hidden");
      } else {
        lcdOverlay.classList.add("hidden");
      }

      $("runInfo").innerHTML = `
        <dl>
          <dt>Run ID</dt><dd>${esc(s.run_id || "—")}</dd>
          <dt>State</dt><dd>${esc(s.state)} ${s.pid ? `(pid ${s.pid})` : ""} · UI language: ${esc(s.language || "english")}</dd>
          <dt>Lens</dt><dd>${esc(ln.name || "None")} (${ln.frames || 0} frames)</dd>
          <dt>CFexpress</dt><dd>${cd.inserted ? esc(cd.path || "—") : "Ejected"}</dd>
          <dt>Binary</dt><dd>${esc(s.binary || "—")}</dd>
          <dt>Run dir</dt><dd>${esc(s.run_dir || "—")}</dd>
          <dt>Scanout</dt><dd>${s.width}×${s.height} · seq ${s.seq} · ${s.fps} fps</dd>
          <dt>Rec / Preview</dt><dd>phase=${esc(s.rec_phase || "unknown")} · preview=${esc(s.preview_health || "unknown")} · ready=${s.input_ready ? "yes" : "no"}${s.rec_fault ? ` · fault=${esc(s.rec_fault)}` : ""}</dd>
          <dt>LCD</dt><dd>prod ${producerFrames} · scans ${composedScans} · ser ${serverSerialized} · sent ${serverSent} · rx/dec ${received}/${decoded} · paint/rAF ${submitted}/${refreshes} · skip ${skipped} · stale ${rejected} · err ${frameErrors}</dd>
        </dl>
        <pre class="cmdline">${esc(s.cmdline || "")}</pre>
      `;
    } catch (e) {
      if (!frameTransitions && request >= statusApplied) $("detail").textContent = e.message;
    } finally {
      statusPending--;
    }
  }

  // ---- Logs polling + colored formatting + tag muting ----
  function formatErrLine(line) {
    const m = line.match(/^([A-Z0-9_]{3,24})\b(.*)$/);
    const isBad = /Z9_UNKNOWN|ERROR|FATAL|ASSERT/i.test(line);
    const isWarn = !isBad && /Z9_I2C|warn/i.test(line);
    const cls = isBad ? "bad" : isWarn ? "warn" : "";
    const inner = m
      ? `<span class="tag">${esc(m[1])}</span>${esc(m[2])}`
      : esc(line);
    return cls ? `<span class="${cls}">${inner}</span>` : inner;
  }

  let errDirty = false;
  function isStderrVisible() {
    if (document.body.classList.contains("dock-closed")) return false;
    const tab = document.querySelector('.dock .tab[data-tab="stderr"]');
    return !!(tab && tab.classList.contains("on"));
  }

  function renderErrLog() {
    errDirty = false;
    const f = $("errFilter").value.trim();
    let re = null;
    if (f.startsWith("/") && f.endsWith("/") && f.length > 2) {
      try { re = new RegExp(f.slice(1, -1), "i"); } catch {}
    }
    let mutedCount = 0;
    const filtered = errLines.filter((l) => {
      const m = l.match(/^([A-Z0-9_]{3,24})\b/);
      if (m && mutedTags.has(m[1])) { mutedCount++; return false; }
      if (!f) return true;
      return re ? re.test(l) : l.toLowerCase().includes(f.toLowerCase());
    });
    const pre = $("errLog");
    pre.innerHTML = filtered.slice(-800).map(formatErrLine).join("\n");
    if (errFollow) pre.scrollTop = pre.scrollHeight;
    $("stderrCount").textContent = String(errLines.length);
    $("errMuted").textContent = mutedCount ? `${mutedCount} muted (click tag to toggle)` : "";

    const tbody = $("tagTable").querySelector("tbody");
    const rows = [...tagCounts.entries()].sort((a, b) => b[1] - a[1]).slice(0, 30);
    tbody.innerHTML = rows
      .map(([tag, cnt]) => `<tr data-tag="${esc(tag)}" class="${mutedTags.has(tag) ? "muted" : ""}" title="Click to mute/unmute · Shift+click to filter"><td>${esc(tag)}</td><td>${cnt}</td></tr>`)
      .join("");
  }

  let logsPending = false, serialLines = [];
  resetLogs = () => {
    errSeq = serSeq = 0;
    errLines = [];
    serialLines = [];
    tagCounts.clear();
    $("errLog").textContent = $("conLog").textContent = "";
    $("stderrCount").textContent = "0";
    errDirty = true;
  };
  async function pollLogs() {
    if (logsPending || frameTransitions || document.hidden || document.body.classList.contains("dock-closed")) return;
    const generation = frameGeneration;
    logsPending = true;
    try {
      const [er, sr] = await Promise.all([
        fetch(`/api/logs?kind=stderr&after=${errSeq}`).then((r) => r.json()),
        fetch(`/api/logs?kind=serial&after=${serSeq}`).then((r) => r.json()),
      ]);
      if (generation !== frameGeneration) return;
      if (er.lines && er.lines.length) {
        errSeq = er.seq;
        for (const line of er.lines) {
          errLines.push(line);
          const m = line.match(/^([A-Z0-9_]{3,24})\b/);
          if (m) tagCounts.set(m[1], (tagCounts.get(m[1]) || 0) + 1);
        }
        if (errLines.length > 3000) errLines = errLines.slice(-3000);
        if (isStderrVisible()) {
          renderErrLog();
        } else {
          errDirty = true;
          $("stderrCount").textContent = String(errLines.length);
        }
      }
      if (sr.lines && sr.lines.length) {
        serSeq = sr.seq;
        const pre = $("conLog");
        serialLines = serialLines.concat(sr.lines).slice(-4000); // Same bound as the server's LogBuffer.
        pre.textContent = serialLines.join("\n");
        if (conFollow) pre.scrollTop = pre.scrollHeight;
      }
    } catch (e) {
      if (generation === frameGeneration) $("errMuted").textContent = e.message;
    } finally {
      logsPending = false;
    }
  }

  // ---- Battery charge & microphone simulator ----
  let battTimer = null, audioTimer = null;
  if ($("battRange")) {
    $("battRange").oninput = () => {
      $("battLabel").textContent = $("battRange").value + "%";
      clearTimeout(battTimer);
      const charge = { ...cameraStamp(), pct: +$("battRange").value };
      battTimer = setTimeout(async () => {
        try { await postJSON("/api/battery", charge); }
        catch (e) { toast(e.message, true); }
      }, 250);
    };
  }
  if ($("sceneType")) {
    $("sceneType").onchange = async (event) => {
      const field = event.target;
      field.disabled = true;
      try { await postJSON("/api/scene", { scene: field.value }); }
      catch (e) { toast(e.message, true); }
      finally { field.disabled = false; }
    };
  }
  // ---- Simulated connections (developer tools, Hardware) ----
  const simControls = {
    simTimecode: ["timecode", (v) => ["/api/timecode", { fps: v }]],
    simWifi: ["wifi", (v) => ["/api/wifi", { preset: v }]],
    simHdmi: ["hdmi", (v) => ["/api/hdmi", { enabled: true, attached: v === "on" }]],
    simUsb: ["usb", (v) => ["/api/usb", v === "none" ? { enabled: true, attached: false } : { enabled: true, attached: true, mode: v }]],
    simPower: ["external_power", (v) => ["/api/power", { enabled: true, external_pd: v === "on" }]],
    tempSensor: ["temperatures.sensor", (v) => ["/api/temperature", { sensor: +v }]],
    tempProcessor: ["temperatures.processor", (v) => ["/api/temperature", { processor: +v }]],
    tempCard: ["temperatures.card", (v) => ["/api/temperature", { card: +v }]],
  };
  const simBusy = new Set();
  window.zrSyncSimulation = (st) => {
    if (!st?.simulation) return;
    const live = st.state === "running" || st.state === "paused";
    for (const [id, [field]] of Object.entries(simControls)) {
      const el = $(id);
      if (!el || simBusy.has(id)) continue;
      el.disabled = !live;
      const value = field.split(".").reduce((o, k) => o?.[k], st.simulation);
      const text = typeof value === "boolean" ? (value ? "on" : "off") : String(value);
      if (document.activeElement !== el && el.value !== text) el.value = text;
    }
  };
  for (const [id, [, request]] of Object.entries(simControls)) {
    if (!$(id)) continue;
    $(id).onchange = async (event) => {
      const field = event.target;
      if (field.value === "" || !field.checkValidity()) {
        toast(field.validationMessage || "Enter a temperature", true);
        field.blur();
        return;
      }
      const [path, body] = request(field.value);
      simBusy.add(id);
      field.disabled = true;
      try { await postJSON(path, { ...cameraStamp(), ...body }); }
      catch (e) { toast(e.message, true); }
      finally { simBusy.delete(id); field.disabled = false; field.blur(); }
    };
  }
  const showAudio = () => {
    const off = $("audioType").value === "off";
    $("audioLevel").disabled = off;
    $("audioLabel").textContent = off ? "–" : $("audioLevel").value.replace("-", "−") + " dB";
  };
  const sendAudio = () => {
    showAudio();
    clearTimeout(audioTimer);
    const audio = { ...cameraStamp(), type: $("audioType").value, level_db: +$("audioLevel").value };
    audioTimer = setTimeout(async () => {
      try { await postJSON("/api/audio", audio); }
      catch (e) { toast(e.message, true); }
    }, 250);
  };
  if ($("audioType")) { $("audioType").onchange = sendAudio; $("audioLevel").oninput = sendAudio; }
  let hwSynced;
  window.zrSyncHw = (st) => {
    if (!st || st.battery_pct === undefined || !$("battRange")) return;
    const key = JSON.stringify([st.boot_id, st.run_id, st.battery_pct, st.audio_sim]);
    if (hwSynced === key) return;
    hwSynced = key;
    $("battRange").value = st.battery_pct; $("battLabel").textContent = st.battery_pct + "%";
    const a = String(st.audio_sim || "mix:-12").replace(/\//g, ":").split(":");
    $("audioType").value = a[0]; if (a[1]) { $("audioLevel").value = a[1]; }
    showAudio();
  };

  // ---- Focus ring of the synthetic AF lens (slider NEAR..inf, wheel, J/K) ----
  let focusDragUntil = 0, focusSendTimer = null, focusPending = null;
  function focusText(f) {
    if (!f) return "–";
    return `${f.permille / 10 | 0}%`;
  }
  function syncFocus(f, attached) {
    $("focusRange").disabled = !f || !attached;
    $("focusAM").disabled = !f;
    $("focusAMLabel").textContent = f ? (f.mf_switch ? "M" : "A") : "–";
    $("focusAM").textContent = f && f.mf_switch ? "Set to A" : "Set to M";
    if (!f) { $("focusLabel").textContent = "–"; return; }
    if (Date.now() > focusDragUntil) $("focusRange").value = f.permille;
    $("focusLabel").textContent = focusText(f);
  }
  async function sendFocus(body) {
    try {
      const generation = frameGeneration;
      const r = await postJSON("/api/focus", body);
      if (generation !== frameGeneration) return;
      if (r.focus) { $("focusLabel").textContent = focusText(r.focus); if (Date.now() > focusDragUntil) $("focusRange").value = r.focus.permille; }
    } catch (e) { toast(e.message, true); }
  }
  function queueFocusPos(v) {
    focusPending = { ...cameraStamp(), pos: v };
    if (focusSendTimer) return;
    focusSendTimer = setTimeout(async () => {
      focusSendTimer = null;
      const p = focusPending; focusPending = null;
      if (p !== null) await sendFocus(p);
    }, 60);
  }
  if ($("focusRange")) {
    $("focusRange").addEventListener("input", () => {
      focusDragUntil = Date.now() + 1500;
      queueFocusPos(+$("focusRange").value);
    });
    if ($("focusAM")) $("focusAM").onclick = () => sendFocus({ mf_switch: $("focusAMLabel").textContent !== "M" });
    $("focusGroup").addEventListener("wheel", (e) => {
      if ($("focusRange").disabled) return;
      e.preventDefault();
      focusDragUntil = Date.now() + 800;
      const clicks = (e.deltaY < 0 ? 1 : -1) * (e.shiftKey ? 10 : 2);
      $("focusRange").value = Math.max(0, Math.min(1000, +$("focusRange").value + clicks * 5));
      sendFocus({ delta: clicks });
    }, { passive: false });
  }

  // ---- Lens hot-plug & CFexpress card controls ----
  if ($("lensToggle")) {
    $("lensToggle").onclick = async () => {
      const next = !$("lensToggle").dataset.on;
      try {
        await postJSON("/api/lens", { attached: next });
        toast(next ? "Lens attached" : "Lens detached");
        pollStatus();
      } catch (e) { toast(e.message, true); }
    };
  }
  if ($("cardToggle")) {
    $("cardToggle").onclick = async () => {
      const inserted = !!$("cardToggle").dataset.on;
      const action = inserted ? "eject" : "attach";
      try {
        await postJSON("/api/card", { action, media_generation: mediaGeneration });
        toast(inserted ? "Card ejected" : "Card inserted");
        pollStatus();
      } catch (e) { toast(e.message, true); }
    };
  }
  if ($("cardFormat")) {
    $("cardFormat").onclick = async () => {
      if (!confirm("Replace the card with a blank one? Its recordings will be deleted.")) return;
      try {
        toast("Creating a blank card…");
        await postJSON("/api/card", { action: "format", media_generation: mediaGeneration });
        toast("Blank card ready");
        pollStatus();
      } catch (e) { toast(e.message, true); }
    };
  }

  // ---- Header actions + dock persistence ----
  const setDock = (open) => {
    document.body.classList.toggle("dock-closed", !open);
    $("dockToggle").setAttribute("aria-checked", String(open));
    try { localStorage.setItem("zrui.dev", open ? "1" : "0"); } catch {}
    if (open && errDirty && isStderrVisible()) renderErrLog();
    if (open) pollLogs();
  };
  try { setDock(localStorage.getItem("zrui.dev") === "1"); } catch { setDock(false); }
  $("dockToggle").onclick = () => setDock(document.body.classList.contains("dock-closed"));

  // ---- More menu and dialogs ----
  const more = $("moreMenu");
  const setMore = (open, focus = false) => {
    more.hidden = !open;
    $("moreBtn").setAttribute("aria-expanded", String(open));
    if (focus) (open ? more.querySelector("button:not(:disabled)") : $("moreBtn")).focus();
  };
  $("moreBtn").onclick = (e) => setMore(more.hidden, e.detail === 0);
  more.addEventListener("click", () => setMore(false));
  more.addEventListener("keydown", (e) => {
    const items = [...more.querySelectorAll("button:not(:disabled)")];
    const i = items.indexOf(document.activeElement);
    const step = { ArrowDown: 1, ArrowUp: -1 }[e.key];
    if (step) { e.preventDefault(); items[(i + step + items.length) % items.length].focus(); }
    else if (e.key === "Tab") setMore(false);
  });
  document.addEventListener("pointerdown", (e) => { if (!e.target.closest(".menu-wrap")) setMore(false); });
  $("keysBtn").onclick = () => $("keysDlg").showModal();
  $("creditsBtn").onclick = () => $("creditsDlg").showModal();
  document.querySelectorAll("dialog").forEach((d) => d.addEventListener("click", (e) => { if (e.target === d) d.close(); }));
  const overlayOpen = () => !more.hidden || !!document.querySelector("dialog[open]");
  // A slider or a list keeps the keyboard after a click; give it back to the camera.
  document.querySelectorAll(".sim input").forEach((el) => el.addEventListener("pointerup", () => el.blur()));
  document.querySelectorAll(".sim select").forEach((el) => el.addEventListener("change", () => el.blur()));

  $("power").onclick = async () => {
    try {
      const s = await changeCamera("/api/power");
      toast(s.state === "off" ? "Camera powered off" : "Starting camera…");
      pollStatus();
    } catch (e) { toast(e.message, true); }
  };
  if ($("recoverLens")) $("recoverLens").onclick = async (e) => {
    const button = e.currentTarget;
    button.disabled = true;
    try {
      await changeCamera("/api/restart", { recovery_lens: true, run_id: button.dataset.runId });
      toast("Restarting with a manual lens");
      pollStatus();
    } catch (e) { toast(e.message, true); }
    finally { button.disabled = false; }
  };
  $("restart").onclick = async () => {
    try {
      await changeCamera("/api/restart");
      toast("Restarting camera…");
      pollStatus();
    } catch (e) { toast(e.message, true); }
  };
  $("pause").onclick = async () => {
    try {
      const res = await postJSON("/api/pause");
      toast(res.state === "paused" ? "Paused" : "Resumed");
      pollStatus();
    } catch (e) { toast(e.message, true); }
  };
  $("shot").onclick = async () => {
    try {
      const res = await postJSON("/api/screenshot");
      toast(`Saved ${res.file}`);
    } catch (e) { toast(e.message, true); }
  };
  function toggleZoom(force) {
    const z = $("zoom");
    const open = force !== undefined ? force : z.hidden;
    if (!open) {
      releaseZoomTouches();
      for (const release of shutterReleases) release();
    } else releaseRearTouches();
    z.hidden = !open;
    if (open && frameSeq) zoomCtx.drawImage(lcd, 0, 0);
  }
  $("zoomBtn").onclick = () => toggleZoom();
  $("zoomClose").onclick = () => toggleZoom(false);
  $("zoom").addEventListener("click", (e) => { if (e.target === $("zoom")) toggleZoom(false); });

  // ---- Camera buttons (z63ui hold/release semantics) + 2-stage shutter ----
  document.querySelectorAll("[data-key]").forEach((btn) => {
    const key = btn.dataset.key;
    btn.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || btn.getAttribute("aria-disabled") === "true") return;
      e.preventDefault();
      btn.setPointerCapture(e.pointerId);
      holdKey(key);
    });
    const up = () => releaseKey(key);
    btn.addEventListener("pointerup", up);
    btn.addEventListener("pointercancel", up);
    btn.addEventListener("lostpointercapture", up);
  });

  const shutterReleases = [];
  function bindTwoStageShutter(el) {
    if (!el) return;
    let shTimer = 0;
    let recHeld = false, pointer = null;
    el.addEventListener("contextmenu", (e) => e.preventDefault());
    el.addEventListener("pointerdown", (e) => {
      if (pointer !== null || ![0, 2].includes(e.button)) return;
      if (e.button === 2 && $("recBtn").getAttribute("aria-disabled") === "true") return;
      e.preventDefault();
      pointer = e.pointerId;
      el.setPointerCapture(pointer);
      if (e.button === 2) {
        recHeld = true;
        holdKey("movie");
        return;
      }
      if (e.button !== 0) return;
      holdKey("half");
      if (!e.shiftKey) {
        shTimer = window.setTimeout(() => holdKey("full"), 180);
      }
    });
    const shUp = (e) => {
      if (pointer === null || (e?.pointerId != null && e.pointerId !== pointer)) return;
      pointer = null;
      clearTimeout(shTimer);
      shTimer = 0;
      if (recHeld) { recHeld = false; releaseKey("movie"); }
      releaseKey("full");
      releaseKey("half");
    };
    shutterReleases.push(shUp);
    el.addEventListener("pointermove", e => { if (e.buttons === 0) shUp(e); });
    el.addEventListener("pointerup", shUp);
    el.addEventListener("pointercancel", shUp);
    el.addEventListener("lostpointercapture", shUp);
  }
  bindTwoStageShutter($("shutterBtn"));
  bindTwoStageShutter($("rearTopShutter"));

  // ≡ button on rear = MENU
  const mb = $("menuBarsBtn");
  if (mb) {
    let mbKey = null;
    mb.addEventListener("contextmenu", (e) => e.preventDefault());
    mb.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      if (e.button) return;
      mb.setPointerCapture(e.pointerId);
      mbKey = "menu";
      mb.classList.add("held");
      holdKey(mbKey);
    });
    const mbUp = () => {
      mb.classList.remove("held");
      if (mbKey) { releaseKey(mbKey); mbKey = null; }
    };
    window.addEventListener("blur", mbUp);
    mb.addEventListener("pointerup", mbUp);
    mb.addEventListener("pointercancel", mbUp);
    mb.addEventListener("lostpointercapture", mbUp);
  }

  // ---- Setup (presets.json): short names here, every preset in the developer tools ----
  let setupMenu = [];
  function syncSetup(s, busy) {
    const i = s.preset?.state === "done" ? setupMenu.findIndex((m) => m.presets.at(-1) === s.preset.name) : -1;
    const value = i < 0 ? "" : String(i);
    const ready = s.state === "running" && !s.firmware_fault && !s.graphics_fault && !busy;
    const sel = $("setupSel");
    sel.disabled = !ready;
    if (!setupBusy && document.activeElement !== sel) sel.value = value;
    document.querySelectorAll("#setupTable button").forEach((b) => { b.disabled = !ready; });
  }
  async function runSetup(label, presets) {
    const camera = cameraStamp();
    setupBusy = true;
    toast(`Setting up ${label}…`);
    pollStatus();
    try {
      for (const name of presets) await postJSON("/api/ai/preset", { ...camera, name });
      toast(`${label} is ready`);
    } catch (e) {
      toast(`${label} could not be set up. ${e.message}`, true);
    }
    setupBusy = false;
    pollStatus();
  }
  async function loadSetups() {
    const sel = $("setupSel");
    try {
      setupMenu = (await (await fetch("/api/presets/menu", { cache: "no-store" })).json()).menu;
      for (const [i, m] of setupMenu.entries()) {
        let g = [...sel.querySelectorAll("optgroup")].find((x) => x.label === m.group);
        if (!g) { g = document.createElement("optgroup"); g.label = m.group; sel.append(g); }
        g.append(new Option(m.label, String(i)));
      }
      const g = document.createElement("optgroup");
      g.label = "Developer";
      g.append(new Option("All setups…", "dev"));
      sel.append(g);
      const all = await (await fetch("/api/presets", { cache: "no-store" })).json();
      const tb = $("setupTable").querySelector("tbody");
      for (const [name, desc] of Object.entries(all)) {
        const tr = tb.insertRow();
        const b = document.createElement("button");
        b.className = "mini"; b.textContent = "Run";
        b.onclick = () => runSetup(name, [name]);
        tr.insertCell().append(b);
        tr.insertCell().textContent = name;
        tr.insertCell().textContent = desc;
      }
    } catch (e) { toast(e.message, true); }
  }
  loadSetups();
  $("setupSel").onchange = () => {
    const v = $("setupSel").value;
    if (v === "dev") {
      $("setupSel").value = "";
      pollStatus();
      setDock(true);
      $("tabs").querySelector('[data-tab="setups"]').click();
      return;
    }
    runSetup(setupMenu[v].label, setupMenu[v].presets);
  };

  // ---- Instance manager ----
  async function refreshInstances() {
    const tb = $("instTable").querySelector("tbody");
    try {
      const r = await fetch("/api/instances", { cache: "no-store" });
      const d = await r.json();
      tb.innerHTML = "";
      for (const it of d.instances) {
        const tr = document.createElement("tr");
        const tag = it.this || it.mine ? " (this window)" : it.orphan ? " (left over)" : "";
        const where = [it.firmware, it.where, it.url].filter(Boolean).join(" · ");
        tr.innerHTML = `<td>${esc(`${it.kind} ${it.pid}${tag}`)}</td><td>${it.cpu.toFixed(0)} %</td>` +
          `<td>${it.rss_mib} MB</td><td>${esc(it.elapsed)}</td><td class="where">${esc(where)}</td><td></td>`;
        if (!it.this && !it.mine) {
          const b = document.createElement("button");
          b.className = "mini"; b.textContent = "Stop";
          b.onclick = async () => {
            if (!confirm(`Stop ${it.kind} ${it.pid}?\n${it.firmware || it.command}`)) return;
            try { await postJSON("/api/instances/kill", { pid: it.pid }); toast("Stopped"); }
            catch (e) { toast(e.message, true); }
            refreshInstances();
          };
          tr.lastChild.appendChild(b);
        }
        tb.appendChild(tr);
      }
    } catch (e) { tb.innerHTML = `<tr><td colspan=6>${esc(e.message)}</td></tr>`; }
  }
  if ($("instBtn")) {
    $("instBtn").onclick = () => { $("instPanel").showModal(); refreshInstances(); };
    setInterval(() => { if ($("instPanel").open) refreshInstances(); }, 3000);
  }

  // Top-plate Power button mirrors main Power button
  if ($("topPowerBtn")) $("topPowerBtn").onclick = () => $("power").click();

  // Photo / Video selector switch
  async function setPhotoVideo(mode) {
    try {
      await postJSON("/api/selector", { mode });
      if ($("pvSlider")) $("pvSlider").dataset.mode = mode;
      toast(mode === "photo" ? "Photo" : "Video");
    } catch (e) { toast(e.message, true); }
  }
  if ($("pvSlider")) {
    $("pvSlider").onclick = () => {
      const cur = $("pvSlider").dataset.mode || "photo";
      setPhotoVideo(cur === "photo" ? "video" : "photo");
    };
  }
  document.querySelectorAll(".pv-lbl").forEach((lbl) => {
    lbl.addEventListener("click", () => setPhotoVideo(lbl.dataset.pv));
  });

  // Dials (click + mouse wheel on knurled wheels!)
  async function sendDial(dial, delta) {
    try { await postJSON("/api/key", { dial, delta }); }
    catch (e) { toast(e.message, true); }
  }
  // Zoom rocker (− W / + T): held while the mouse button / W,T key is down.
  // Full speed by default, Shift = light press. Server auto-releases after 30 s.
  let leverDir = "", leverDelivery = Promise.resolve();
  function setLever(dir, light) {
    if (dir === leverDir) return;
    leverDir = dir;
    document.querySelectorAll("[data-lever]").forEach((b) => b.classList.toggle("on", b.dataset.lever === dir));
    const body = { ...cameraStamp(), ...(dir ? { dir, speed: light ? 2 : 8 } : { value: 0 }) };
    leverDelivery = leverDelivery.then(() => postJSON("/api/lever", body)).catch((e) => toast(e.message, true));
  }
  document.querySelectorAll("[data-lever]").forEach((btn) => {
    btn.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      btn.setPointerCapture?.(e.pointerId);
      setLever(btn.dataset.lever, e.shiftKey);
    });
    for (const ev of ["pointerup", "pointercancel", "lostpointercapture"]) {
      btn.addEventListener(ev, () => setLever(""));
    }
    btn.addEventListener("contextmenu", (e) => e.preventDefault());
  });
  document.querySelectorAll("[data-dial]").forEach((btn) => {
    btn.addEventListener("click", () => sendDial(Number(btn.dataset.dial), Number(btn.dataset.delta)));
  });
  function bindWheelDial(el, dialIdx) {
    if (!el) return;
    el.addEventListener("wheel", (e) => {
      e.preventDefault();
      const d = (e.deltaY || e.deltaX) > 0 ? 1 : -1;
      sendDial(dialIdx, d);
    }, { passive: false });
  }
  bindWheelDial($("rearMainDial"), 0);
  bindWheelDial($("frontSubDial"), 1);

  // ---- Keyboard shortcuts ----
  const KB_MAP = {
    m: "menu", r: "movie", l: "liveview", p: "play", x: "delete", e: "exp-mode", o: "release-mode",
    "1": "fn2", "2": "exp-mode", "3": "fn3",
    h: "half", f: "full", " ": "full",
    ArrowUp: "up", ArrowDown: "down", ArrowLeft: "left", ArrowRight: "right",
    Enter: "center",
  };
  const downCodes = new Map();

  window.addEventListener("keydown", (e) => {
    if (e.key === "Escape" && !$("zoom").hidden) { toggleZoom(false); return; }
    if (e.key === "Escape" && !more.hidden) { setMore(false, true); return; }
    if (overlayOpen()) return;
    if (["INPUT", "TEXTAREA", "SELECT"].includes(document.activeElement?.tagName)) return;
    if (e.metaKey || e.ctrlKey || e.altKey) return;
    const low = e.key.length === 1 ? e.key.toLowerCase() : e.key;
    if (low === "z") { toggleZoom(); return; }
    if (low === "s") { $("shot").click(); return; }
    if (low === "d") { $("dockToggle").click(); return; }
    if (low === "v") {
      const cur = $("pvSlider")?.dataset.mode || "photo";
      setPhotoVideo(cur === "photo" ? "video" : "photo");
      return;
    }
    if (low === "w" || low === "t") {
      e.preventDefault();
      if (!e.repeat) setLever(low.toUpperCase(), e.shiftKey);
      return;
    }
    if (low === "j" || low === "k") {
      e.preventDefault();
      sendFocus({ delta: (low === "k" ? 1 : -1) * (e.shiftKey ? 10 : 2) });
      return;
    }
    if (e.key === "[") { sendDial(0, -1); return; }
    if (e.key === "]") { sendDial(0, 1); return; }
    if (e.key === ",") { sendDial(1, -1); return; }
    if (e.key === ".") { sendDial(1, 1); return; }
    const k = KB_MAP[low];
    if (!k || (k === "movie" && $("recBtn").getAttribute("aria-disabled") === "true")) return;
    e.preventDefault();
    if (downCodes.has(e.code)) return;
    downCodes.set(e.code, k);
    holdKey(k);
  });
  window.addEventListener("keyup", (e) => {
    const lk = e.key.length === 1 ? e.key.toLowerCase() : e.key;
    if ((lk === "w" || lk === "t") && leverDir === lk.toUpperCase()) { setLever(""); return; }
    const k = downCodes.get(e.code);
    if (!k) return;
    downCodes.delete(e.code);
    releaseKey(k);
  });
  releaseInputs = () => {
    releaseRearTouches();
    releaseZoomTouches();
    for (const release of shutterReleases) release();
    downCodes.clear();
    releaseAllKeys();
    setLever("");
  };
  window.addEventListener("blur", releaseInputs);
  window.addEventListener("pagehide", releaseInputs);

  // ---- Dock tabs, filters, HMP monitor ----
  $("tabs").addEventListener("click", (e) => {
    const btn = e.target.closest("button[data-tab]");
    if (!btn) return;
    const t = btn.dataset.tab;
    document.querySelectorAll("#tabs button").forEach((b) => b.classList.toggle("on", b.dataset.tab === t));
    document.querySelectorAll(".dock .tab").forEach((p) => p.classList.toggle("on", p.dataset.tab === t));
    if (t === "stderr" && errDirty) renderErrLog();
    if (t === "parity") { refreshParity(); refreshInspector(); }
  });

  // ---- HW-Parity & Debug inspector (on-demand only) ----
  let parityAuto = true;
  let parityMcuNoise = false;
  function isParityVisible() {
    if (document.body.classList.contains("dock-closed")) return false;
    const tab = document.querySelector('.dock .tab[data-tab="parity"]');
    return !!(tab && tab.classList.contains("on"));
  }
  let parityRequest;
  const sameObservation = sample => sample && sample.boot_id === frameBoot &&
    sample.run_id === frameRun && sample.media_generation === mediaGeneration;

  // Counted inside QEMU, so a slow browser does not hide a single bad scan.
  function scanText(w) {
    if (!w?.available) return "Unavailable";
    const list = (row) => Object.entries(row || {}).filter(([k, n]) => n && k in (w.bad_scans || {}) && k !== "HOST_LOSS" &&
      !(w.info_kinds || []).includes(k))
      .map(([k, n]) => `${k} ${n}`).join(", ") || "none";
    const longest = Object.values(w.longest_run || {}).reduce((n, r) => Math.max(n, r.scans), 0);
    return `${w.scans} scans · last ${w.window_s} s: ${list(w.window?.delta)} · since boot: ${list(w.bad_scans)}` +
      ` · longest run ${longest} · host lost ${w.host_loss?.pictures ?? 0} pictures` +
      (w.recorder?.without_window ? ` · ${w.recorder.without_window} incidents without a record` : "");
  }

  async function refreshParity() {
    parityRequest?.abort();
    const request = parityRequest = new AbortController();
    try {
      const r = await fetch("/api/diag/parity", { cache: "no-store", signal: request.signal });
      if (!r.ok) throw new Error("Parity unavailable");
      const d = await r.json();
      if (request !== parityRequest) return;
      $("parityGrid").textContent = "";
      if (d.running && (!sameObservation(d.telemetry) || !d.telemetry.valid || !d.telemetry.seq)) {
        throw new Error(d.telemetry?.error || "No current observation for this camera and medium.");
      }
      $("parityMcuNoise").disabled = !d.running;
      parityMcuNoise = !!d.mcu_noise_inject;
      if ($("parityMcuNoise")) {
        $("parityMcuNoise").textContent = `MCU Noise: ${parityMcuNoise ? "ON (0x02)" : "Off"}`;
        $("parityMcuNoise").classList.toggle("on", parityMcuNoise);
      }
      if ($("parityAlerts")) {
        $("parityAlerts").innerHTML = (d.alerts || [])
          .map((a) => `<div class="parity-alert ${esc(a.level)}"><b>${esc(a.code)}</b>: ${esc(a.message)}</div>`)
          .join("");
      }
      if ($("parityGrid") && d.running) {
        const g = d.geometry || {}, f = d.fw || {};
        $("parityGrid").innerHTML = `
          <dl>
            <dt>Observation</dt><dd>#${d.telemetry.seq} · LCD ${d.telemetry.start_frame}–${d.telemetry.end_frame} · ${d.telemetry.elapsed_ms} ms</dd>
            <dt>D980 Sensor</dt><dd>${g.d980.w}×${g.d980.h}</dd>
            <dt>Video RAW</dt><dd>${g.vraw.w}×${g.vraw.h} (ep ${g.vraw.epoch})</dd>
            <dt>Secondary Sensor</dt><dd>${g.vsec.route ? "ON" : "off"} · ${g.vsec.w}×${g.vsec.h} (ep ${g.vsec.epoch})</dd>
            <dt>LV1 F1 (0x15423100)</dt><dd>${g.lv1.src_w}×${g.lv1.src_h} → <b>${g.lv1.w}×${g.lv1.h}</b> (scale ${g.lv1.sx}/${g.lv1.sy})</dd>
            <dt>1548 Direct</dt><dd><b>${g.e1548_direct.w}×${g.e1548_direct.h}</b> @ (${g.e1548_direct.x}, ${g.e1548_direct.y})</dd>
            <dt>LCD / Pipeline</dt><dd>${g.lcd.w}×${g.lcd.h} · raw ${g.lcd.raw_frames} · lcd ${g.lcd.frames} · rejects ${g.lcd.rejects}</dd>
            <dt>L0 requests</dt><dd>${g.lcd.has_telemetry
              ? `${g.lcd.l0_commits} total · last second ${g.lcd.l0_cps} · peak ${g.lcd.l0_peak}/s · max gap ${g.lcd.l0_gap_ms} ms`
              : "Unavailable"}</dd>
            <dt>Preview LUT since boot</dt><dd>${g.lcd.has_telemetry
              ? `${g.lcd.lut_req} requests · ${g.lcd.lut_scans} scans · ${g.lcd.lut_miss} possible drops`
              : "Unavailable"}</dd>
            <dt>LUT misses</dt><dd>${d.lut_lifecycle?.lut_confirmed_misses ?? "–"} confirmed · ${d.lut_lifecycle?.lut_transition_misses ?? "–"} transitions · ${d.lut_lifecycle?.lut_suspected_misses ?? "–"} suspected</dd>
            <dt>Every LCD scan</dt><dd>${esc(scanText(d.scan_watch))}</dd>
            <dt>Timing</dt><dd>${esc(`${d.timing?.profile ?? "–"} · ${d.timing?.state ?? "–"}`)}</dd>
            <dt>DSP timing</dt><dd>${d.lut_lifecycle?.lut_before_dsp_complete_scans ?? "–"} early · ${d.lut_lifecycle?.lut_wrong_generation_scans ?? "–"} wrong generation</dd>
            <dt>Shoot / REC</dt><dd>state=${f.shoot_state} · rec=${f.recording ? "REC" : "stby"} (${esc(f.rec_flags || "–")})</dd>
            <dt>WORK / OUT</dt><dd>WORK=${f.movie_work} · OUT=${f.movie_out}</dd>
            <dt>Format</dt><dd>codec=${f.codec} · size=${f.r3d_size} · rate=${f.r3d_rate}</dd>
          </dl>`;
      }
    } catch (e) {
      if (request !== parityRequest) return;
      $("parityGrid").textContent = "";
      $("parityAlerts").textContent = e.message;
    } finally {
      if (request === parityRequest) parityRequest = undefined;
    }
  }
  if ($("parityRefresh")) $("parityRefresh").onclick = () => { refreshParity(); refreshInspector(); };
  if ($("parityAuto")) $("parityAuto").onclick = () => { parityAuto = !parityAuto; $("parityAuto").classList.toggle("on", parityAuto); };
  if ($("parityBundle")) $("parityBundle").onclick = () => { window.open("/api/diag/bundle?download=1", "_blank"); };
  if ($("parityMcuNoise")) $("parityMcuNoise").onclick = async () => {
    try { await postJSON("/api/diag/mcu-noise", { enabled: !parityMcuNoise }); refreshParity(); } catch (e) { toast(e.message, true); }
  };
  /* Frame Inspector (default OFF, zero overhead until toggled on) */
  const emptyInspector = () => ({ enabled: false, paused: false, frames: [], timeline: [], strict: false, cache: false });
  let fiState = emptyInspector(), fiAbort, fiBusy = 0;
  let fiIdx = 0, fiStatusRequest = 0, fiImageRequest = 0;
  resetDiagnostics = () => {
    parityRequest?.abort();
    parityRequest = undefined;
    $("parityGrid").textContent = $("parityAlerts").textContent = "";
    $("parityMcuNoise").disabled = true;
    resetInspector();
  };
  function resetInspector() {
    fiAbort?.abort();
    fiStatusRequest++;
    fiImageRequest++;
    fiState = emptyInspector();
    fiIdx = 0;
    const canvas = $("fiCanvas");
    canvas.getContext("2d").clearRect(0, 0, canvas.width, canvas.height);
    $("fiMeta").textContent = "";
    $("fiPos").textContent = "0 / 0";
    $("fiToggle").textContent = "Inspector: Off";
    $("fiToggle").classList.remove("on");
    for (const id of ["fiStrict", "fiCache", "fiExport", "fiPause", "fiSlider", "fiPrev", "fiNext"]) {
      $(id).disabled = true;
    }
  }
  async function fiRenderSelected() {
    const request = ++fiImageRequest;
    fiAbort?.abort();
    const frames = fiState.frames || [];
    const slider = $("fiSlider");
    const cv = $("fiCanvas");
    const ctx = cv.getContext("2d");
    const clearPreview = (message) => {
      ctx.clearRect(0, 0, cv.width, cv.height);
      $("fiMeta").textContent = message;
    };
    fiIdx = Math.max(0, Math.min(fiIdx, frames.length - 1));
    slider.max = String(Math.max(0, frames.length - 1));
    slider.value = String(fiIdx);
    slider.disabled = frames.length < 2;
    $("fiPrev").disabled = fiIdx === 0;
    $("fiNext").disabled = fiIdx >= frames.length - 1;
    $("fiExport").disabled = !frames.length;
    $("fiPos").textContent = frames.length ? `${fiIdx + 1} / ${frames.length}` : "0 / 0";
    const f = frames[fiIdx];
    const views = $("fiView");
    for (const key of ["alpha", "video"]) {
      const option = views.querySelector(`option[value="${key}"]`);
      const available = f && fiState[`has_${key}`] !== false && (f[`has_${key}`] ?? fiState[`has_${key}`] ?? false);
      option.disabled = !available;
      option.textContent = (key === "alpha" ? "Alpha" : "Video") + (available ? "" : " (unavailable)");
      if (!available && views.value === key) views.value = "composed";
    }
    if (!frames.length) {
      clearPreview(!fiState.enabled ? "Inspector disabled." : fiState.paused ? "Paused. No frames." : "Recording... waiting for frames.");
      return;
    }
    if (!sameObservation(f.telemetry)) {
      $("fiExport").disabled = true;
      clearPreview("Frame has no matching camera and medium observation.");
      return;
    }
    const view = views.value;
    if (view === "diff" && !fiIdx) {
      clearPreview(`Seq #${f.seq}: no previous frame in buffer.`);
      return;
    }
    const url = view === "diff"
      ? `/api/diag/inspector/diff?a=${frames[fiIdx - 1].seq}&b=${f.seq}&gain=4`
      : `/api/diag/inspector/frame?seq=${f.seq}&view=${encodeURIComponent(view)}`;
    try {
      fiAbort = new AbortController();
      const r = await fetch(url, { cache: "no-store", signal: fiAbort.signal });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      if (r.headers.get("X-Frame-Boot") !== frameBoot || r.headers.get("X-Frame-Run") !== frameRun ||
          Number(r.headers.get("X-Frame-Seq")) !== f.seq) throw new Error("Inspector frame changed");
      const w = Number(r.headers.get("X-Frame-Width") || f.w);
      const h = Number(r.headers.get("X-Frame-Height") || f.h);
      const rgb = new Uint8Array(await r.arrayBuffer());
      if (request !== fiImageRequest) return;
      if (rgb.length !== w * h * 3) throw new Error("Invalid RGB frame");
      cv.width = w; cv.height = h;
      const img = ctx.createImageData(w, h);
      const d = img.data;
      for (let i = 0, j = 0; i < rgb.length; i += 3, j += 4) {
        d[j] = rgb[i]; d[j + 1] = rgb[i + 1]; d[j + 2] = rgb[i + 2]; d[j + 3] = 255;
      }
      ctx.putImageData(img, 0, 0);
    } catch (e) {
      if (request === fiImageRequest) clearPreview(`Seq #${f.seq} unavailable (${e.message}).`);
      return;
    }
    if ($("fiMeta")) {
      const hex = (v) => v != null ? "0x" + Number(v).toString(16) : "-";
      const lines = [
        `Seq #${f.seq} (${f.w}x${f.h})  Buf: ${fiState.count}/${fiState.capacity} (${fiState.memory_kb || 0} KB)`,
        `Bank: req=${f.req_bank ?? "-"} scan=${f.scan_bank ?? "-"}  L0mask=${f.l0_mask ?? "-"} L1mask=${f.l1_mask ?? "-"}`,
        `Color: ${hex(f.color_addr)}  Alpha: ${hex(f.alpha_addr)}`,
        `Video Y: ${hex(f.video_y)}  UV: ${hex(f.video_uv)}`,
        `Gen: RAW=${f.raw_gen ?? "-"} LV1=${f.lv1_gen ?? "-"}  LUT route=${f.fw_route ?? "-"} sel=${f.fw_select ?? "-"}`,
        `Sync flags: ${hex(f.sync_flags)}`,
        f.telemetry.valid ? `QMP observation #${f.telemetry.seq}` : `No matching telemetry. ${f.telemetry.error}`,
      ];
      $("fiMeta").textContent = lines.join("\n");
    }
  }
  async function refreshInspector() {
    if (!isParityVisible()) return;
    const request = ++fiStatusRequest;
    fiBusy++;
    try {
      const r = await fetch("/api/diag/inspector/status", { cache: "no-store" });
      if (!r.ok) throw new Error(`Inspector HTTP ${r.status}`);
      const st = await r.json();
      if (request !== fiStatusRequest) return;
      if (st.boot_id !== frameBoot || st.run_id !== frameRun || !sameObservation(st.telemetry)) {
        throw new Error("Inspector status belongs to a different camera or medium.");
      }
      const selectedSeq = fiState.frames[fiIdx]?.seq;
      fiState = { ...fiState, ...st };
      for (const [id, key] of [["fiStrict", "strict"], ["fiCache", "cache"]]) {
        if (!$(id)) continue;
        $(id).disabled = !st.telemetry.valid || typeof st[key] !== "boolean";
        $(id).classList.toggle("on", st[key] === true);
      }
      const cap = $("fiCap");
      if (![...cap.options].some(o => Number(o.value) === st.capacity)) {
        cap.add(new Option(String(st.capacity), String(st.capacity)));
      }
      cap.value = String(st.capacity);
      if ($("fiToggle")) {
        $("fiToggle").textContent = !st.enabled ? "Inspector: Off" : st.paused ? "Inspector: Paused" : "Inspector: REC";
        $("fiToggle").classList.toggle("on", !!st.enabled);
      }
      if ($("fiPause")) {
        $("fiPause").disabled = !st.enabled;
        $("fiPause").textContent = st.paused ? "Resume" : "Pause";
        $("fiPause").classList.toggle("on", !!st.paused);
      }
      const selected = st.frames.findIndex(f => f.seq === selectedSeq);
      fiIdx = (st.enabled && !st.paused) || selected < 0 ? st.frames.length - 1 : selected;
      await fiRenderSelected();
    } catch (e) {
      if (request === fiStatusRequest) {
        resetInspector();
        $("fiMeta").textContent = e.message;
      }
    } finally {
      fiBusy--;
    }
  }
  if ($("fiToggle")) $("fiToggle").onclick = async () => {
    try { await postJSON("/api/diag/inspector/config", { enabled: !fiState.enabled }); await refreshInspector(); } catch (e) { toast(e.message, true); }
  };
  if ($("fiPause")) $("fiPause").onclick = async () => {
    try { await postJSON("/api/diag/inspector/config", { paused: !fiState.paused }); await refreshInspector(); } catch (e) { toast(e.message, true); }
  };
  if ($("fiClear")) $("fiClear").onclick = async () => {
    try { await postJSON("/api/diag/inspector/config", { clear: true }); fiIdx = 0; await refreshInspector(); } catch (e) { toast(e.message, true); }
  };
  if ($("fiCap")) $("fiCap").onchange = async () => {
    try { await postJSON("/api/diag/inspector/config", { capacity: Number($("fiCap").value) }); await refreshInspector(); } catch (e) { toast(e.message, true); }
  };
  for (const [id, key, option] of [["fiStrict", "strict", "strict_display"], ["fiCache", "cache", "cache_coherency"]]) {
    if (!$(id)) continue;
    $(id).disabled = true;
    $(id).onclick = async () => {
      $(id).disabled = true;
      try { await postJSON("/api/diag/inspector/config", { [option]: !fiState[key] }); }
      catch (e) { toast(e.message, true); }
      finally { await refreshInspector(); }
    };
  }
  if ($("fiExport")) $("fiExport").onclick = () => {
    const f = (fiState.frames || [])[fiIdx];
    const prev = fiIdx > 0 ? fiState.frames[fiIdx - 1] : null;
    const qs = f ? `?seq=${f.seq}${prev ? `&compare=${prev.seq}` : ""}` : "";
    window.open(`/api/diag/inspector/export${qs}`, "_blank");
  };
  if ($("fiPrev")) $("fiPrev").onclick = () => { fiIdx = Math.max(0, fiIdx - 1); fiRenderSelected(); };
  if ($("fiNext")) $("fiNext").onclick = () => { fiIdx = Math.min((fiState.frames || []).length - 1, fiIdx + 1); fiRenderSelected(); };
  if ($("fiSlider")) $("fiSlider").oninput = () => { fiIdx = Number($("fiSlider").value); fiRenderSelected(); };
  if ($("fiView")) $("fiView").onchange = () => { fiRenderSelected(); };
  setInterval(() => {
    if (!parityAuto || !isParityVisible() || document.hidden) return;
    // Aborting a fetch does not cancel the underlying QMP batch.
    if (!parityRequest) refreshParity();
    if (!fiBusy && fiState.enabled) refreshInspector();
  }, 1500);
  $("errFilter").addEventListener("input", renderErrLog);
  $("errFollow").onclick = () => { errFollow = !errFollow; $("errFollow").classList.toggle("on", errFollow); };
  $("conFollow").onclick = () => { conFollow = !conFollow; $("conFollow").classList.toggle("on", conFollow); };
  $("errClear").onclick = () => { errLines = []; tagCounts.clear(); renderErrLog(); postJSON("/api/logs/clear", { kind: "stderr" }).catch(() => {}); };
  $("conClear").onclick = () => { serialLines = []; $("conLog").textContent = ""; postJSON("/api/logs/clear", { kind: "serial" }).catch(() => {}); };
  $("tagTable").addEventListener("click", (e) => {
    const tr = e.target.closest("tr[data-tag]");
    if (!tr) return;
    const tag = tr.dataset.tag;
    if (e.shiftKey) {
      $("errFilter").value = tag;
    } else if (mutedTags.has(tag)) {
      mutedTags.delete(tag);
    } else {
      mutedTags.add(tag);
    }
    renderErrLog();
  });

  async function runHmp(cmd) {
    const log = $("monLog");
    const cmdLine = document.createElement("span");
    cmdLine.className = "cmd";
    cmdLine.textContent = `(qemu) ${cmd}\n`;
    log.appendChild(cmdLine);
    try {
      const res = await postJSON("/api/hmp", { cmd });
      log.appendChild(document.createTextNode((res.output || "(ok)") + "\n"));
    } catch (e) {
      const errSpan = document.createElement("span");
      errSpan.className = "bad";
      errSpan.textContent = `ERROR: ${e.message}\n`;
      log.appendChild(errSpan);
    }
    log.scrollTop = log.scrollHeight;
  }
  $("monChips").addEventListener("click", (e) => {
    const c = e.target.closest("button.chip");
    if (c) runHmp(c.textContent.trim());
  });
  $("monForm").addEventListener("submit", (e) => {
    e.preventDefault();
    const cmd = $("monInput").value.trim();
    if (!cmd) return;
    $("monInput").value = "";
    runHmp(cmd);
  });

  // ---- LCD Touchscreen (pointer/touch on both rear #lcd and 1:1 #zoomLcd) ----
  // Both canvases feed one physical panel. Serialize releases across view changes.
  let lastSent = "";
  let inflight = false;
  const pending = [];

  // Keep contact boundaries even when the previous HTTP request is slow.
  // Only adjacent moves within the same contact may replace each other.
  function sendTouch(val, move) {
    if (val === lastSent) return;
    lastSent = val;
    const tail = pending[pending.length - 1];
    const stamp = cameraStamp();
    if (move && tail?.move && tail.boot_id === stamp.boot_id && tail.run_id === stamp.run_id) tail.val = val;
    else pending.push({val, move, ...stamp});
    if (!inflight) drainTouches();
  }

  async function drainTouches() {
    inflight = true;
    while (pending.length) {
      const {val, boot_id, run_id} = pending.shift();
      try {
        await postJSON("/api/touch", { value: val, boot_id, run_id });
      } catch (e) {
        if (!pending.length) lastSent = "";
        toast(e.message, true);
      }
    }
    inflight = false;
  }

  function attachTouch(canvas) {
    if (!canvas) return;
    const host = canvas.parentElement;
    const active = new Map(); // pointerId -> { x, y, dot }
    function coords(e) {
      const r = canvas.getBoundingClientRect();
      const w = curW || 1280, h = curH || 800;
      const boxW = Math.max(1, r.width), boxH = Math.max(1, r.height);
      let cw = boxW, ch = boxH, ox = 0, oy = 0;
      if (boxW * h > boxH * w) {
        cw = boxH * (w / h);
        ox = (boxW - cw) / 2;
      } else if (boxW * h < boxH * w) {
        ch = boxW * (h / w);
        oy = (boxH - ch) / 2;
      }
      const nx = Math.max(0, Math.min(1, (e.clientX - r.left - ox) / Math.max(1, cw)));
      const ny = Math.max(0, Math.min(1, (e.clientY - r.top - oy) / Math.max(1, ch)));
      return {
        x: Math.min(w - 1, Math.round(nx * w)),
        y: Math.min(h - 1, Math.round(ny * h)),
        px: e.clientX - r.left,
        py: e.clientY - r.top,
      };
    }

    function flush(move = false) {
      if (!active.size) {
        sendTouch("up");
        return;
      }
      const pts = [...active.values()].slice(0, 2).map((p) => `${p.x}:${p.y}`);
      sendTouch(pts.join("+"), move);
    }

    canvas.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 && e.pointerType === "mouse") return;
      if (curState !== "running") return;
      e.preventDefault();
      canvas.setPointerCapture(e.pointerId);
      const c = coords(e);
      const dot = document.createElement("div");
      dot.className = "touchdot";
      dot.style.left = `${c.px}px`;
      dot.style.top = `${c.py}px`;
      host.appendChild(dot);
      active.set(e.pointerId, { x: c.x, y: c.y, dot });
      flush();
    });

    canvas.addEventListener("pointermove", (e) => {
      const entry = active.get(e.pointerId);
      if (!entry) return;
      if (e.buttons === 0) return lift(e);
      e.preventDefault();
      const c = coords(e);
      entry.x = c.x;
      entry.y = c.y;
      entry.dot.style.left = `${c.px}px`;
      entry.dot.style.top = `${c.py}px`;
      flush(true);
    });

    const lift = (e) => {
      const entry = active.get(e.pointerId);
      if (!entry) return;
      active.delete(e.pointerId);
      entry.dot.classList.add("up");
      setTimeout(() => entry.dot.remove(), 220);
      flush();
    };
    canvas.addEventListener("pointerup", lift);
    canvas.addEventListener("pointercancel", lift);
    canvas.addEventListener("lostpointercapture", lift);
    const release = () => {
      if (!active.size) return;
      for (const entry of active.values()) entry.dot.remove();
      active.clear();
      flush();
    };
    return release;
  }
  const releaseRearTouches = attachTouch(lcd);
  const releaseZoomTouches = attachTouch(zoomLcd);

  pollStatus();
  setInterval(() => { if (!document.hidden && !statusPending) pollStatus(); }, 800);
  document.addEventListener("visibilitychange", () => {
    if (document.hidden) releaseRefresh();
    else pollStatus();
  });
  setInterval(pollLogs, 600);
  frameLoop();
})();
