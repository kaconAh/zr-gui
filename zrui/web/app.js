(() => {
  const $ = (id) => document.getElementById(id);
  const lcd = $("lcd");
  const lcdCtx = lcd.getContext("2d");
  const zoomLcd = $("zoomLcd");
  const zoomCtx = zoomLcd.getContext("2d");
  const lcdOverlay = $("lcdOverlay");

  const esc = (s) => s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");

  let frameSeq = 0;
  let imgData = lcdCtx.createImageData(1280, 800);
  let errSeq = 0;
  let serSeq = 0;
  let errLines = [];
  let tagCounts = new Map();
  let mutedTags = new Set();
  let errFollow = true;
  let conFollow = true;
  let curState = "off";
  let lastComposed = 0;
  let lastMcuTotal = 0;
  let prevStats = { shown: 0, composed: 0, t: performance.now() };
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
  // with a 120ms minimum hold so fast mouse/trackpad clicks pass camera debounce)
  const MIN_HOLD_MS = 200;  // video LV samples MCU keys slower than photo LV
  const heldSet = new Set();
  const heldAt = new Map();
  const relTimers = new Map();
  function syncKeys() {
    document.querySelectorAll("[data-key]").forEach((el) => {
      el.classList.toggle("held", heldSet.has(el.dataset.key));
    });
    const shActive = heldSet.has("full") || heldSet.has("half");
    if ($("shutterBtn")) $("shutterBtn").classList.toggle("held", shActive);
    if ($("rearTopShutter")) $("rearTopShutter").classList.toggle("held", shActive);
    if ($("tallyLed")) $("tallyLed").classList.toggle("rec", heldSet.has("movie"));
    postJSON("/api/keys", { keys: [...heldSet] }).catch((e) => toast(e.message, true));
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
      body: JSON.stringify(body),
    });
    const data = await r.json();
    if (!r.ok || data.error) throw new Error(data.error || `HTTP ${r.status}`);
    return data;
  }

  // ---- Live scanout long-poll loop ----
  async function frameLoop() {
    while (true) {
      // Hidden tab: no frame polling (saves CPU, and lets an unused instance idle out).
      if (document.hidden) {
        await new Promise((res) => document.addEventListener("visibilitychange", res, { once: true }));
        continue;
      }
      try {
        const r = await fetch(`/api/frame?after=${frameSeq}`, { cache: "no-store" });
        if (r.status === 200) {
          const seq = Number(r.headers.get("X-Frame-Seq") || "0");
          const w = Number(r.headers.get("X-Frame-Width") || "1280");
          const h = Number(r.headers.get("X-Frame-Height") || "800");
          const buf = new Uint8Array(await r.arrayBuffer());
          curW = w; curH = h;
          if (w !== lcd.width || h !== lcd.height) {
            lcd.width = zoomLcd.width = w;
            lcd.height = zoomLcd.height = h;
            imgData = lcdCtx.createImageData(w, h);
          }
          const dst32 = new Uint32Array(imgData.data.buffer);
          const n = w * h;
          for (let i = 0, j = 0; i < n; i++, j += 3) {
            dst32[i] = 0xff000000 | (buf[j + 2] << 16) | (buf[j + 1] << 8) | buf[j];
          }
          lcdCtx.putImageData(imgData, 0, 0);
          if (!$("zoom").hidden) zoomCtx.putImageData(imgData, 0, 0);
          lcdOverlay.classList.add("hidden");
          frameSeq = seq;
        }
      } catch {
        await new Promise((res) => setTimeout(res, 400));
      }
    }
  }

  // ---- FPS counter (z63ui style: WxH · composed/s · new/s) ----
  setInterval(() => {
    const now = performance.now();
    const dt = Math.max(0.001, (now - prevStats.t) / 1000);
    const shownRate = (frameSeq - prevStats.shown) / dt;
    const compRate = (lastComposed - prevStats.composed) / dt;
    prevStats = { shown: frameSeq, composed: lastComposed, t: now };
    $("fps").textContent =
      curState === "off"
        ? ""
        : `${frameSeq ? `${curW}×${curH}` : "No picture"} · ${Math.max(0, compRate).toFixed(0)} drawn/s · ${Math.max(0, shownRate).toFixed(0)} new/s`;
  }, 1000);

  // ---- Status & telemetry polling ----
  const STATES = { off: "Off", starting: "Starting…", running: "Running", paused: "Paused", stopped: "Stopped" };
  let setupBusy = false;
  async function pollStatus() {
    try {
      const r = await fetch("/api/status", { cache: "no-store" });
      const s = await r.json();
      curState = s.state;
      if (window.zrSyncHw) window.zrSyncHw(s);
      const bootSetup = ["waiting for boot", "running"].includes(s.preset?.state);
      const busy = s.state === "running" && !s.firmware_fault && (setupBusy || bootSetup);
      $("state").textContent = s.firmware_fault ? "Firmware error" : busy ? "Setting up…" : STATES[s.state] || s.state;
      $("pill").className = "pill " + (s.firmware_fault ? "stopped" : busy ? "starting" : s.state);
      $("detail").textContent = s.firmware_fault ? "Restart the camera." : s.detail || "";
      $("detail").title = s.firmware_fault || s.detail || "";
      syncSetup(s, busy);
      // aria-disabled, not disabled: a button disabled while held would never be released
      $("recBtn").textContent = { starting: "Starting…", recording: "Stop", stopping: "Stopping…" }[s.rec] || "Record";
      $("recBtn").setAttribute("aria-disabled", String(["starting", "wait"].includes(s.rec)));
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
      lastComposed = sc.frames ?? s.seq ?? 0;
      const mcuTotal = (mcu.tx_frames ?? 0) + (mcu.rx_frames ?? 0);
      if (mcuTotal !== lastMcuTotal) {
        lastMcuTotal = mcuTotal;
        flashCardLed();
      }
      $("mFrames").textContent = String(lastComposed);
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
      } else if (s.seq === 0) {
        lcdOverlay.textContent = "Starting…";
        lcdOverlay.classList.remove("hidden");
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
        </dl>
        <pre class="cmdline">${esc(s.cmdline || "")}</pre>
      `;
    } catch {}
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

  async function pollLogs() {
    try {
      const [er, sr] = await Promise.all([
        fetch(`/api/logs?kind=stderr&after=${errSeq}`).then((r) => r.json()),
        fetch(`/api/logs?kind=serial&after=${serSeq}`).then((r) => r.json()),
      ]);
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
        pre.textContent += (pre.textContent ? "\n" : "") + sr.lines.join("\n");
        if (conFollow) pre.scrollTop = pre.scrollHeight;
      }
    } catch {}
  }

  // ---- Battery charge & microphone simulator ----
  let battTimer = null, audioTimer = null;
  if ($("battRange")) {
    $("battRange").oninput = () => {
      $("battLabel").textContent = $("battRange").value + "%";
      clearTimeout(battTimer);
      battTimer = setTimeout(async () => {
        try { await postJSON("/api/battery", { pct: +$("battRange").value }); }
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
  const showAudio = () => {
    const off = $("audioType").value === "off";
    $("audioLevel").disabled = off;
    $("audioLabel").textContent = off ? "–" : $("audioLevel").value.replace("-", "−") + " dB";
  };
  const sendAudio = () => {
    showAudio();
    clearTimeout(audioTimer);
    audioTimer = setTimeout(async () => {
      try { await postJSON("/api/audio", { type: $("audioType").value, level_db: +$("audioLevel").value }); }
      catch (e) { toast(e.message, true); }
    }, 250);
  };
  if ($("audioType")) { $("audioType").onchange = sendAudio; $("audioLevel").oninput = sendAudio; }
  let hwSynced = false;
  window.zrSyncHw = (st) => {
    if (hwSynced || !st || st.battery_pct === undefined || !$("battRange")) return;
    hwSynced = true;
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
      const r = await postJSON("/api/focus", body);
      if (r.focus) { $("focusLabel").textContent = focusText(r.focus); if (Date.now() > focusDragUntil) $("focusRange").value = r.focus.permille; }
    } catch (e) { toast(e.message, true); }
  }
  function queueFocusPos(v) {
    focusPending = v;
    if (focusSendTimer) return;
    focusSendTimer = setTimeout(async () => {
      focusSendTimer = null;
      const p = focusPending; focusPending = null;
      if (p !== null) await sendFocus({ pos: p });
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
        frameSeq = 0;
        await postJSON("/api/card", { action });
        toast(inserted ? "Card ejected" : "Card inserted");
        pollStatus();
      } catch (e) { toast(e.message, true); }
    };
  }
  if ($("cardFormat")) {
    $("cardFormat").onclick = async () => {
      if (!confirm("Replace the card with a blank one? Its recordings will be deleted.")) return;
      try {
        frameSeq = 0;
        toast("Creating a blank card…");
        await postJSON("/api/card", { action: "format" });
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
      const s = await postJSON("/api/power");
      if (s.state === "starting") { frameSeq = 0; errSeq = 0; serSeq = 0; errLines = []; tagCounts.clear(); }
      toast(s.state === "off" ? "Camera powered off" : "Starting camera…");
      pollStatus();
    } catch (e) { toast(e.message, true); }
  };
  if ($("recoverLens")) $("recoverLens").onclick = async (e) => {
    const button = e.currentTarget;
    button.disabled = true;
    try {
      await postJSON("/api/restart", { recovery_lens: true, run_id: button.dataset.runId });
      frameSeq = 0; errSeq = 0; serSeq = 0; errLines = []; tagCounts.clear();
      toast("Restarting with a manual lens");
      pollStatus();
    } catch (e) { toast(e.message, true); }
    finally { button.disabled = false; }
  };
  $("restart").onclick = async () => {
    try {
      frameSeq = 0; errSeq = 0; serSeq = 0; errLines = []; tagCounts.clear();
      await postJSON("/api/restart");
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
    z.hidden = !open;
    if (open) zoomCtx.putImageData(imgData, 0, 0);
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

  function bindTwoStageShutter(el) {
    if (!el) return;
    let shTimer = 0;
    let recHeld = false;
    el.addEventListener("contextmenu", (e) => e.preventDefault());
    el.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      el.setPointerCapture(e.pointerId);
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
    const shUp = () => {
      clearTimeout(shTimer);
      if (recHeld) { recHeld = false; releaseKey("movie"); }
      releaseKey("full");
      releaseKey("half");
    };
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
    mb.addEventListener("pointerup", mbUp);
    mb.addEventListener("pointercancel", mbUp);
    mb.addEventListener("lostpointercapture", mbUp);
  }

  // ---- Setup (presets.json): short names here, every preset in the developer tools ----
  let setupMenu = [];
  function syncSetup(s, busy) {
    const i = s.preset?.state === "done" ? setupMenu.findIndex((m) => m.presets.at(-1) === s.preset.name) : -1;
    const value = i < 0 ? "" : String(i);
    const ready = s.state === "running" && !s.firmware_fault && !busy;
    const sel = $("setupSel");
    sel.disabled = !ready;
    if (!setupBusy && document.activeElement !== sel) sel.value = value;
    document.querySelectorAll("#setupTable button").forEach((b) => { b.disabled = !ready; });
  }
  async function runSetup(label, presets) {
    setupBusy = true;
    toast(`Setting up ${label}…`);
    pollStatus();
    try {
      for (const name of presets) await postJSON("/api/ai/preset", { name });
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
  let leverDir = "";
  function setLever(dir, light) {
    if (dir === leverDir) return;
    leverDir = dir;
    document.querySelectorAll("[data-lever]").forEach((b) => b.classList.toggle("on", b.dataset.lever === dir));
    const body = dir ? { dir, speed: light ? 2 : 8 } : { value: 0 };
    postJSON("/api/lever", body).catch((e) => toast(e.message, true));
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
  window.addEventListener("blur", () => setLever(""));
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
    m: "menu", r: "movie", l: "liveview", p: "play", d: "disp", x: "delete", e: "exp-mode", o: "release-mode",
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
    if (!k) return;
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
  window.addEventListener("blur", () => {
    downCodes.clear();
    releaseAllKeys();
  });

  // ---- Dock tabs, filters, HMP monitor ----
  $("tabs").addEventListener("click", (e) => {
    const btn = e.target.closest("button[data-tab]");
    if (!btn) return;
    const t = btn.dataset.tab;
    document.querySelectorAll("#tabs button").forEach((b) => b.classList.toggle("on", b.dataset.tab === t));
    document.querySelectorAll(".dock .tab").forEach((p) => p.classList.toggle("on", p.dataset.tab === t));
    if (t === "stderr" && errDirty) renderErrLog();
  });
  $("errFilter").addEventListener("input", renderErrLog);
  $("errFollow").onclick = () => { errFollow = !errFollow; $("errFollow").classList.toggle("on", errFollow); };
  $("conFollow").onclick = () => { conFollow = !conFollow; $("conFollow").classList.toggle("on", conFollow); };
  $("errClear").onclick = () => { errLines = []; tagCounts.clear(); renderErrLog(); postJSON("/api/logs/clear", { kind: "stderr" }).catch(() => {}); };
  $("conClear").onclick = () => { $("conLog").textContent = ""; postJSON("/api/logs/clear", { kind: "serial" }).catch(() => {}); };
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
  function attachTouch(canvas) {
    if (!canvas) return;
    const host = canvas.parentElement;
    const active = new Map(); // pointerId -> { x, y, dot }
    let lastSent = "";
    let inflight = false;
    let queued = null;

    function sendTouch(val) {
      if (val === lastSent && !inflight) return;
      if (inflight) { queued = val; return; }
      inflight = true;
      lastSent = val;
      postJSON("/api/touch", { value: val }).catch(() => {}).finally(() => {
        inflight = false;
        if (queued !== null) {
          const next = queued;
          queued = null;
          sendTouch(next);
        }
      });
    }

    function coords(e) {
      const r = canvas.getBoundingClientRect();
      const nx = Math.max(0, Math.min(1, (e.clientX - r.left) / Math.max(1, r.width)));
      const ny = Math.max(0, Math.min(1, (e.clientY - r.top) / Math.max(1, r.height)));
      return {
        x: Math.round(nx * (curW || 1280)),
        y: Math.round(ny * (curH || 800)),
        px: e.clientX - r.left,
        py: e.clientY - r.top,
      };
    }

    function flush() {
      if (!active.size) {
        sendTouch("up");
        return;
      }
      const pts = [...active.values()].slice(0, 2).map((p) => `${p.x}:${p.y}`);
      sendTouch(pts.join("+"));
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
      e.preventDefault();
      const c = coords(e);
      entry.x = c.x;
      entry.y = c.y;
      entry.dot.style.left = `${c.px}px`;
      entry.dot.style.top = `${c.py}px`;
      flush();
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
  }
  attachTouch(lcd);
  attachTouch(zoomLcd);

  pollStatus();
  pollLogs();
  setInterval(pollStatus, 800);
  setInterval(pollLogs, 600);
  frameLoop();
})();
