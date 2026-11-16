/* SL6801 GUI frontend — no frameworks, no CDN. */
"use strict";

const $ = (sel, root = document) => root.querySelector(sel);
const $$ = (sel, root = document) => Array.from(root.querySelectorAll(sel));

const el = {
  body: document.body,
  canvas: $("#screen"),
  ctx: $("#screen").getContext("2d", { alpha: false, desynchronized: true }),
  empty: $("#screen-empty"),
  chipState: $("#chip-state"),
  chipStateText: $("#chip-state-text"),
  chipFps: $("#chip-fps"),
  chipUptime: $("#chip-uptime"),
  chipClock: $("#chip-clock"),
  led: $("#led"),
  ledLabel: $("#led-label"),
  tState: $("#t-state"),
  tPid: $("#t-pid"),
  tGdb: $("#t-gdb"),
  tFps: $("#t-fps"),
  tUptime: $("#t-uptime"),
  tSeq: $("#t-seq"),
  tFw: $("#t-fw"),
  tHash: $("#t-hash"),
  tVersion: $("#t-version"),
  shotRow: $("#shot-row"),
  shotThumb: $("#shot-thumb"),
  shotPath: $("#shot-path"),
  shotLink: $("#shot-link"),
  btnStart: $("#btn-start"),
  btnStop: $("#btn-stop"),
  btnRestart: $("#btn-restart"),
  btnShot: $("#btn-shot"),
  btnRec: $("#btn-record"),
  recIcon: $("#rec-icon"),
  recLabel: $("#rec-label"),
  recSub: $("#rec-sub"),
  keyLast: $("#key-last"),
  keyHeld: $("#key-held"),
  battSlider: $("#batt-slider"),
  battReadout: $("#batt-readout"),
  blSlider: $("#bl-slider"),
  blReadout: $("#bl-readout"),
  volRange: $("#vol-range"),
  volReadout: $("#vol-readout"),
  volNote: $("#vol-note"),
  rtcInput: $("#rtc-input"),
  rtcApply: $("#rtc-apply"),
  hwSynced: $("#hw-synced"),
  log: $("#log"),
  toast: $("#toast"),
};

el.ctx.imageSmoothingEnabled = false;

const BATT_MV = [3350, 3550, 3600, 3650, 3700, 3750, 3800, 3900, 4000, 4100, 4300];
const BATT_PCT = [0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100];

const ui = {
  status: null,
  seq: -1,
  frameBusy: false,
  frameErrors: 0,
  statusBusy: false,
  offline: false,
  lastLogSeq: -1,
  logMaxSeq: 0,
  logQueue: [],
  logBytes: 0,
  logSeeded: false,
  lastShot: null,
  lastError: "",
  screenOn: true,
  held: new Set(),
  sliderActive: false,
  blActive: false,
  volActive: false,
  volTimer: 0,
  rtcDirty: false,
  toastTimer: 0,
  recorder: null,
  recStream: null,
  recChunks: [],
  recStartedAt: 0,
  recTimer: 0,
  recStopping: false,
};

/* Virtual SD card browser state (UI only; the backend owns the FAT32 image). */
const sdState = {
  path: "/",
  data: null,
  attached: false,
  switched: false,
  requesting: false,
  loadPromise: null,
  loadSeq: 0,
  actionBusy: false,
  uploading: false,
  lastFetch: 0,
  lastError: "",
  errorShown: false,
};

/* Firmware PCM bridge for recording; created eagerly so the AudioContext
 * can be resumed inside the REC click gesture. */
const fwAudio = window.SlAudio ? window.SlAudio.create() : null;

/* Telemetry spectrum analyser: taps firmware PCM directly, so it keeps
 * working with the speaker muted and the volume at zero. */
const spectrum = window.SlSpectrum ? window.SlSpectrum.create($("#spectrum")) : null;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

function pad2(n) {
  return String(n).padStart(2, "0");
}

function fmtUptime(seconds) {
  const s = Math.max(0, Math.floor(Number(seconds) || 0));
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const sec = s % 60;
  return `${pad2(h)}:${pad2(m)}:${pad2(sec)}`;
}

function updateClock() {
  const d = new Date();
  el.chipClock.textContent = `${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
}

function batteryInfo(code) {
  const c = Math.max(0, Math.min(127, Number(code) || 0));
  const mv = 2800 + (c & 0x7f) * 14.173;
  let pct;
  if (mv <= BATT_MV[0]) pct = 0;
  else if (mv >= BATT_MV[BATT_MV.length - 1]) pct = 100;
  else {
    pct = 0;
    for (let i = 0; i < BATT_MV.length - 1; i += 1) {
      if (mv >= BATT_MV[i] && mv <= BATT_MV[i + 1]) {
        pct = BATT_PCT[i] + ((mv - BATT_MV[i]) / (BATT_MV[i + 1] - BATT_MV[i])) * 10;
        break;
      }
    }
  }
  return {
    code: c,
    hex: `0x${c.toString(16).toUpperCase().padStart(2, "0")}`,
    mv: Math.round(mv),
    pct: Math.round(pct),
  };
}

function toast(message, kind = "info") {
  el.toast.textContent = message;
  el.toast.className = `toast show ${kind === "error" ? "err" : kind === "ok" ? "ok" : ""}`.trim();
  window.clearTimeout(ui.toastTimer);
  ui.toastTimer = window.setTimeout(() => {
    el.toast.className = "toast";
  }, 4200);
}

async function api(path, options = {}) {
  const opts = { cache: "no-store", ...options };
  if (opts.body && !opts.headers) opts.headers = { "Content-Type": "application/json" };
  const res = await fetch(path, opts);
  let data = {};
  const text = await responseText(res);
  if (text) {
    try {
      data = JSON.parse(text);
    } catch {
      data = {};
    }
  }
  if (!res.ok) throw new Error(data.error || `HTTP ${res.status}`);
  return data;
}

async function responseText(res) {
  try {
    return await res.text();
  } catch {
    return "";
  }
}

function setChipState(state, label) {
  el.chipState.dataset.state = state;
  el.chipStateText.textContent = label;
  el.body.dataset.state = state;
}

function showEmpty(title, detail) {
  const span = el.empty.querySelector("span");
  const small = el.empty.querySelector("small");
  if (span.textContent !== title) span.textContent = title;
  if (small.textContent !== detail) small.textContent = detail;
  el.empty.hidden = false;
}

/* ------------------------------------------------------------------ */
/* frame pump                                                          */
/* ------------------------------------------------------------------ */

function drawFallback(blob) {
  return new Promise((resolve, reject) => {
    const url = URL.createObjectURL(blob);
    const img = new Image();
    img.onload = () => {
      el.ctx.imageSmoothingEnabled = false;
      el.ctx.drawImage(img, 0, 0);
      URL.revokeObjectURL(url);
      resolve();
    };
    img.onerror = () => {
      URL.revokeObjectURL(url);
      reject(new Error("image decode failed"));
    };
    img.src = url;
  });
}

async function frameTick() {
  if (!document.hidden && !ui.frameBusy) {
    ui.frameBusy = true;
    const controller = new AbortController();
    const timer = window.setTimeout(() => controller.abort(), 1600);
    try {
      const res = await fetch(`/api/frame?t=${Date.now()}`, {
        cache: "no-store",
        signal: controller.signal,
      });
      if (res.status === 200) {
        const seq = Number(res.headers.get("X-Frame-Seq") || "0");
        if (seq !== ui.seq) {
          const blob = await res.blob();
          if (typeof createImageBitmap === "function") {
            const bmp = await createImageBitmap(blob);
            el.ctx.imageSmoothingEnabled = false;
            el.ctx.drawImage(bmp, 0, 0);
            if (bmp.close) bmp.close();
          } else {
            await drawFallback(blob);
          }
          ui.seq = seq;
        }
        ui.frameErrors = 0;
        el.empty.hidden = true;
      } else if (res.status === 204) {
        /* No frame yet: the status poll drives the placeholder text. */
      }
    } catch {
      ui.frameErrors += 1;
      if (ui.frameErrors === 8) {
        showEmpty("LINK LOST", "BACKEND UNREACHABLE");
      }
    } finally {
      window.clearTimeout(timer);
      ui.frameBusy = false;
    }
  }
  window.setTimeout(frameTick, 32);
}

/* ------------------------------------------------------------------ */
/* status pump                                                         */
/* ------------------------------------------------------------------ */

function updateButtons(st) {
  el.btnStart.disabled = ["running", "starting", "stopping"].includes(st.state);
  el.btnStop.disabled = st.state !== "running";
  el.btnRestart.disabled = ["stopping"].includes(st.state);
  el.btnShot.disabled = !st.has_frame;
  if (!ui.status) {
    el.btnStop.disabled = true;
    el.btnRestart.disabled = false;
  }
}

function syncSwitchesReal(switches) {
  if (!switches) return;
  if ("screen_border" in switches) {
    document.body.classList.toggle("screen-border-on", Boolean(switches.screen_border));
  }
  $$(".seg").forEach((seg) => {
    const name = seg.dataset.switch;
    if (!(name in switches)) return;
    const on = Boolean(switches[name]);
    seg.setAttribute("aria-checked", String(on));
    $$("button", seg).forEach((button) => {
      button.classList.toggle("on", (button.dataset.val === "1") === on);
    });
  });
}

function updateFirmwarePanel(st) {
  const name = $("#fw-name");
  const meta = $("#fw-meta");
  if (!name || !meta) return;
  const fw = st.fw || {};
  name.textContent = fw.label || "--";
  name.title = fw.path || "";
  const v = st.validation || {};
  const parts = Array.isArray(v.partitions) ? v.partitions.map((p) => p.name).filter(Boolean) : [];
  if (v.boot && v.boot.crc_ok) {
    meta.textContent = `HLKJ ok · ${parts.join(" / ") || "no partitions"} · load CRC ok`;
  } else if (fw.uploaded) {
    meta.textContent = "uploaded · validation unavailable";
  } else {
    meta.textContent = "stock image · drop a dump to validate";
  }
}

function updateBattery(st) {
  if (ui.sliderActive) return;
  const info = st.battery || batteryInfo(Number(el.battSlider.value));
  el.battSlider.value = String(info.code);
  el.battReadout.textContent = `${info.hex} · ${Math.round(info.mv)} mV · ${info.percent ?? info.pct}%`;
}

function setScreenBrightness(percent) {
  const level = Math.max(0, Math.min(100, Number(percent) || 0));
  ui.screenOn = level > 0;
  document.documentElement.style.setProperty("--bl-brightness", String(level / 100));
  updateOverlay();
}

function updateVolume(st) {
  const audio = st.audio || {};
  const value = Number(
    audio.volume !== undefined ? audio.volume : (st.switches ? st.switches.volume : 0),
  );
  const level = Math.max(0, Math.min(100, Number.isFinite(value) ? value : 0));
  if (el.volRange && !ui.volActive) el.volRange.value = String(level);
  const shown = ui.volActive ? Math.max(0, Math.min(100, Number(el.volRange.value) || 0)) : level;
  if (el.volReadout) el.volReadout.textContent = shown === 0 ? "MUTE" : `${shown}%`;
  if (el.volNote && !ui.volActive) {
    el.volNote.textContent = audio.error
      ? "Host gain · firmware volume unavailable"
      : "Firmware player volume · host gain";
  }
}

function updateAudio(st) {
  const note = document.querySelector("#audio-out-note");
  if (!note) return;
  const audio = st.audio || {};
  if (!audio.enabled) {
    note.textContent = "Off · recording is video-only";
    return;
  }
  if (fwAudio && fwAudio.track) {
    note.textContent = "Capturing for video";
    return;
  }
  if (fwAudio && fwAudio.meta) {
    note.textContent = `PCM ${fwAudio.meta.rate || fwAudio.meta.sample_rate || ""} Hz`;
    return;
  }
  if (audio.error) {
    note.textContent = audio.error;
    return;
  }
  note.textContent = "Speaker on · waiting for PCM";
}

function updateBacklight(st) {
  const bl = st.backlight || {};
  const level = Math.max(
    0,
    Math.min(
      100,
      Number(bl.level !== undefined ? bl.level : (st.switches ? st.switches.backlight : 0)) || 0,
    ),
  );
  const on = bl.on !== undefined ? Boolean(bl.on) : level > 0;
  if (!ui.blActive) {
    el.blSlider.value = String(level);
  }
  const shownLevel = ui.blActive ? Math.max(0, Math.min(100, Number(el.blSlider.value) || 0)) : level;
  const shownOn = ui.blActive ? shownLevel > 0 : on;
  el.blReadout.textContent = `${shownLevel}% · ${shownOn && shownLevel > 0 ? "ON" : "OFF"}`;
  setScreenBrightness(shownOn ? shownLevel : 0);
}

function updateOverlay(st) {
  const idle = document.querySelector("#screen-idle");
  const idleCaption = document.querySelector("#idle-caption");
  const sleep = document.querySelector("#screen-sleep");
  const powerOff = document.querySelector("#screen-poweroff");
  const status = st || ui.status;
  const state = status ? status.state : "stopped";
  const isIdle = state === "stopped" || state === "error";
  // Priority: stopped/error -> starting (no state overlay) -> power rail off
  // -> backlight off -> live frame.
  const powerOn = !status || !status.switches || status.switches.power !== false;
  const isPowerOff = Boolean(status) && !isIdle && state === "running" && !powerOn;
  const isSleep =
    Boolean(status) && !isIdle && state === "running" && !isPowerOff && !ui.screenOn;

  if (sleep) sleep.hidden = !isSleep;
  if (powerOff) powerOff.hidden = !isPowerOff;
  if (idle) idle.hidden = !isIdle;
  if (isIdle) {
    el.empty.hidden = true;
    if (idleCaption) {
      idleCaption.textContent =
        state === "error" ? "LINK ERROR · SEE SYSTEM LOG" : "EMULATOR STOPPED";
    }
    return;
  }
  if (isPowerOff || isSleep) {
    el.empty.hidden = true;
    return;
  }
  if (status && status.has_frame) {
    el.empty.hidden = true;
    return;
  }
  if (state === "starting") showEmpty("BOOTING", "PATCHING VIEWTASK");
  else if (state === "running") showEmpty("ACQUIRING", "QMP FRAMEBUFFER");
  else if (state === "error") showEmpty("LINK ERROR", "SEE SYSTEM LOG");
  else showEmpty("NO SIGNAL", "QEMU OFFLINE");
}

function logEntryBytes(entry) {
  return String(entry.message || "").length + String(entry.tag || "").length + 64;
}

function buildLogRow(entry) {
  const row = document.createElement("div");
  const level = ["ok", "warn", "error", "dim"].includes(entry.level) ? entry.level : "info";
  row.className = `log-line ${level}`;
  const t = document.createElement("span");
  t.className = "lt";
  t.textContent = entry.clock || "--:--:--";
  const g = document.createElement("span");
  g.className = "lg";
  g.textContent = entry.tag || "LOG";
  const m = document.createElement("span");
  m.className = "lm";
  m.textContent = entry.message || "";
  row.append(t, g, m);
  return row;
}

/* The server retains at least 4 MiB; keep a comparable budget in the page
 * and append only unseen sequence numbers so status polling (which ships the
 * last 300 lines each time) does not truncate the visible history. */
const CLIENT_LOG_MAX_BYTES = 8 * 1024 * 1024;

function renderLogs(logs, { reset = false } = {}) {
  if (!Array.isArray(logs) || !logs.length) return;
  const lastSeq = Number(logs[logs.length - 1].seq || 0);
  if (lastSeq && lastSeq < ui.logMaxSeq) {
    /* Backend restarted: sequence numbers went backwards. */
    reset = true;
  }
  if (reset) {
    ui.logMaxSeq = 0;
    ui.logQueue = [];
    ui.logBytes = 0;
    el.log.replaceChildren();
  }
  const fresh = logs
    .filter((entry) => Number(entry.seq || 0) > ui.logMaxSeq)
    .sort((a, b) => Number(a.seq || 0) - Number(b.seq || 0));
  if (!fresh.length) return;
  const atBottom = el.log.scrollHeight - el.log.scrollTop - el.log.clientHeight < 36;
  for (const entry of fresh) {
    ui.logMaxSeq = Math.max(ui.logMaxSeq, Number(entry.seq || 0));
    const row = buildLogRow(entry);
    el.log.append(row);
    const bytes = logEntryBytes(entry);
    ui.logQueue.push({ row, bytes });
    ui.logBytes += bytes;
  }
  while (ui.logBytes > CLIENT_LOG_MAX_BYTES && ui.logQueue.length > 1) {
    const old = ui.logQueue.shift();
    ui.logBytes -= old.bytes;
    old.row.remove();
  }
  if (atBottom || reset) el.log.scrollTop = el.log.scrollHeight;
}

async function seedLogs() {
  if (ui.logSeeded) return;
  ui.logSeeded = true;
  try {
    const data = await api("/api/log");
    renderLogs(data.logs || [], { reset: true });
    el.log.scrollTop = el.log.scrollHeight;
  } catch {
    ui.logSeeded = false;
  }
}

function updateShot(st) {
  const shot = st.last_screenshot;
  if (!shot || shot.name === ui.lastShot) return;
  ui.lastShot = shot.name;
  el.shotRow.hidden = false;
  el.shotThumb.src = `${shot.url}?t=${Date.now()}`;
  el.shotPath.textContent = shot.rel || shot.name;
  el.shotLink.href = shot.url;
}

function applyStatus(st) {
  ui.status = st;
  ui.offline = false;
  setChipState(st.state, st.state_label || st.state.toUpperCase());
  el.chipFps.textContent = st.state === "running" ? Number(st.fps || 0).toFixed(1) : "--";
  el.chipUptime.textContent = fmtUptime(st.uptime_s);
  el.ledLabel.textContent =
    st.state === "running" ? "LINK ACTIVE" : st.state === "starting" ? "BOOTING" : st.state === "error" ? "FAULT" : "STANDBY";

  el.tPid.textContent = st.qemu_pid || "--";
  el.tGdb.textContent = `:${st.gdb_port}`;
  el.tSeq.textContent = `${st.frame_seq}${st.has_frame && st.frame_age_s != null ? ` · ${Number(st.frame_age_s).toFixed(2)}s` : ""}`;
  el.tFw.textContent = (st.fw && st.fw.label) || "--";
  el.tFw.title = st.fw ? `${st.fw.version} · ${st.fw.size} bytes` : "";
  el.tHash.textContent = (st.fw && st.fw.hash) || "--";
  el.tVersion.textContent = st.version || "--";

  const keys = st.keys || {};
  el.keyLast.textContent = keys.last || "—";
  el.keyHeld.textContent = (keys.pressed || []).join(" + ") || "—";

  updateButtons(st);
  if (ui.recorder && st.state !== "running") stopRecording("emulator stopped");
  updateRecordUi();
  syncSwitchesReal(st.switches);
  updateFirmwarePanel(st);
  updateBattery(st);
  updateBacklight(st);
  updateVolume(st);
  updateAudio(st);
  updateSdPanel(st);
  updateOverlay(st);
  renderLogs(st.logs);
  updateShot(st);

  if (st.switches && st.switches.rtc && !ui.rtcDirty && document.activeElement !== el.rtcInput) {
    const value = String(st.switches.rtc).replace("T", " ");
    if (el.rtcInput.value !== value) el.rtcInput.value = value;
  }

  if (st.state === "error" && st.error && st.error !== ui.lastError) {
    ui.lastError = st.error;
    toast(`QEMU: ${st.error}`, "error");
  }
  if (st.state === "running") ui.lastError = "";
}

async function refreshStatus() {
  if (ui.statusBusy) return;
  ui.statusBusy = true;
  try {
    const st = await api("/api/status");
    applyStatus(st);
    maybeRefreshSd();
  } catch {
    if (!ui.offline) {
      ui.offline = true;
      setChipState("error", "LINK DOWN");
      el.ledLabel.textContent = "NO LINK";
    }
  } finally {
    ui.statusBusy = false;
  }
}

/* ------------------------------------------------------------------ */
/* controls                                                            */
/* ------------------------------------------------------------------ */

async function control(action) {
  const labels = { start: "Booting QEMU…", stop: "Halting QEMU…", restart: "Cold restart…", screenshot: "Capturing PNG…" };
  toast(labels[action] || action, "info");
  try {
    const res = await api("/api/control", {
      method: "POST",
      body: JSON.stringify({ action }),
    });
    if (action === "screenshot" && res.screenshot) {
      toast(`Screenshot saved: ${res.screenshot.rel}`, "ok");
      ui.lastShot = null;
    } else if (res.accepted === false) {
      toast(`Request ignored (state: ${res.state || "busy"})`, "error");
    }
    window.setTimeout(refreshStatus, 350);
  } catch (err) {
    toast(`${action} failed: ${err.message}`, "error");
  }
}

el.btnStart.addEventListener("click", () => control("start"));
el.btnStop.addEventListener("click", () => control("stop"));
el.btnRestart.addEventListener("click", () => control("restart"));
el.btnShot.addEventListener("click", () => screenshotToFile());

/* Screenshot: open the save dialog first (while the click still counts as
 * a user gesture), then capture the frame and write the chosen file.  If
 * the picker is unavailable/cancelled, fall back to a normal download or
 * just keep the server-side copy. */
function shotFileName() {
  return `sl6801-${recStamp()}.png`;
}

async function screenshotToFile() {
  const suggested = shotFileName();
  const useShell = Boolean(window.slShell && typeof window.slShell.saveFile === "function");
  let handle = null;
  let cancelled = false;

  /* Browser mode: open the picker before the capture, while the click is
   * still a user gesture.  In the AppImage the native GTK dialog is opened
   * by the Electron main process after the frame has been captured. */
  if (!useShell && typeof window.showSaveFilePicker === "function") {
    try {
      handle = await window.showSaveFilePicker({
        suggestedName: suggested,
        types: [{ description: "PNG image", accept: { "image/png": [".png"] } }],
      });
    } catch (err) {
      if (err && err.name === "AbortError") cancelled = true;
      else handle = null;
    }
  }

  let shot;
  try {
    const res = await api("/api/control", {
      method: "POST",
      body: JSON.stringify({ action: "screenshot" }),
    });
    if (res.accepted === false) {
      toast(`Screenshot ignored (state: ${res.state || "busy"})`, "error");
      return;
    }
    shot = res.screenshot;
    ui.lastShot = null;
    window.setTimeout(refreshStatus, 350);
  } catch (err) {
    toast(`Screenshot failed: ${err.message}`, "error");
    return;
  }
  if (!shot) return;

  if (cancelled) {
    toast("Screenshot captured — not saved (dialog cancelled)", "info");
    return;
  }

  let blob;
  try {
    const resp = await fetch(shot.url || `/shot/${encodeURIComponent(shot.name)}`, {
      cache: "no-store",
    });
    if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
    blob = await resp.blob();
  } catch (err) {
    toast(`Screenshot download failed: ${err.message}`, "error");
    return;
  }

  await saveBlobAs(blob, suggested, "PNG image", "image/png", "png", handle);
}

/* ------------------------------------------------------------------ */
/* screen recording (canvas -> MediaRecorder -> .webm)                 */
/* ------------------------------------------------------------------ */

const REC_MIMES = ["video/webm;codecs=vp9", "video/webm;codecs=vp8", "video/webm"];
const REC_MIMES_AUDIO = [
  "video/webm;codecs=vp9,opus",
  "video/webm;codecs=vp8,opus",
  "video/webm",
];

function recordSupported() {
  return typeof window.MediaRecorder === "function" && typeof el.canvas.captureStream === "function";
}

function pickRecordMime(withAudio) {
  if (!recordSupported()) return null;
  const candidates = withAudio ? REC_MIMES_AUDIO : REC_MIMES;
  for (const mime of candidates) {
    try {
      if (MediaRecorder.isTypeSupported(mime)) return mime;
    } catch (_) {
      /* ignore and try the next candidate */
    }
  }
  return "";
}

function recStamp() {
  const d = new Date();
  return `${d.getFullYear()}${pad2(d.getMonth() + 1)}${pad2(d.getDate())}-${pad2(d.getHours())}${pad2(d.getMinutes())}${pad2(d.getSeconds())}`;
}

function fmtBytes(n) {
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KiB`;
  return `${(n / (1024 * 1024)).toFixed(2)} MiB`;
}

/* ------------------------------------------------------------------ */
/* file saving                                                         */
/* ------------------------------------------------------------------ */

/* Save a Blob via, in order: Electron IPC (native save dialog in the
 * AppImage), File System Access API, classic <a download>.  A picker
 * handle opened earlier by a click handler can be passed in so the
 * browser keeps the transient user activation. */
async function saveBlobAs(blob, name, description, mime, ext, preopenedHandle = null) {
  const bridge = window.slShell;
  if (bridge && typeof bridge.saveFile === "function") {
    try {
      const data = await blob.arrayBuffer();
      const res = await bridge.saveFile({
        suggestedName: name,
        description: description || "File",
        mime: mime || blob.type || "",
        ext: ext || "",
        data,
      });
      if (res && res.canceled) {
        toast("Save cancelled", "info");
        return "canceled";
      }
      toast(`Saved ${name} · ${fmtBytes(blob.size)}`, "ok");
      return "saved";
    } catch (err) {
      toast(`Save failed: ${err.message || err}`, "error");
      return "error";
    }
  }

  let handle = preopenedHandle;
  if (!handle && typeof window.showSaveFilePicker === "function") {
    try {
      const mimeType = mime || blob.type || "application/octet-stream";
      const dot = name.lastIndexOf(".");
      const extension = ext ? `.${String(ext).replace(/^\./, "")}` : dot >= 0 ? name.slice(dot) : ".bin";
      handle = await window.showSaveFilePicker({
        suggestedName: name,
        types: [{ description: description || "File", accept: { [mimeType]: [extension] } }],
      });
    } catch (err) {
      if (err && err.name === "AbortError") {
        toast("Save cancelled", "info");
        return "canceled";
      }
      handle = null;
    }
  }

  if (handle) {
    try {
      const writable = await handle.createWritable();
      await writable.write(blob);
      await writable.close();
      toast(`Saved ${name} · ${fmtBytes(blob.size)}`, "ok");
      return "saved";
    } catch (err) {
      if (err && err.name === "AbortError") {
        toast("Save cancelled", "info");
        return "canceled";
      }
      /* picker unavailable or write failed: fall through to a download */
    }
  }

  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = name;
  a.rel = "noopener";
  document.body.appendChild(a);
  a.click();
  a.remove();
  window.setTimeout(() => URL.revokeObjectURL(url), 10000);
  toast(`Downloaded ${name} · ${fmtBytes(blob.size)}`, "ok");
  return "downloaded";
}

function recElapsed() {
  const total = Math.max(0, Math.floor((performance.now() - ui.recStartedAt) / 1000));
  const h = Math.floor(total / 3600);
  const m = Math.floor((total % 3600) / 60);
  const s = total % 60;
  return h > 0 ? `${pad2(h)}:${pad2(m)}:${pad2(s)}` : `${pad2(m)}:${pad2(s)}`;
}

function updateRecordUi() {
  if (!el.btnRec) return;
  const recording = Boolean(ui.recorder);
  el.btnRec.classList.toggle("is-recording", recording);
  el.btnRec.setAttribute("aria-pressed", String(recording));
  if (recording) {
    el.recIcon.textContent = "■";
    el.recLabel.textContent = "STOP REC";
    el.recSub.textContent = `● REC ${recElapsed()}`;
  } else {
    el.recIcon.textContent = "●";
    el.recLabel.textContent = "REC";
    el.recSub.textContent = "CAPTURE SCREEN";
  }

  const st = ui.status;
  const supported = recordSupported();
  const ready = Boolean(st && st.state === "running" && st.has_frame);
  el.btnRec.disabled = !supported || !(recording || ready);
  if (!supported) el.btnRec.title = "MediaRecorder / captureStream is unavailable in this browser";
  else if (!recording && !ready) el.btnRec.title = "Start QEMU and wait for a frame";
  else el.btnRec.title = "";
}

async function saveRecording(blob, name) {
  await saveBlobAs(blob, name, "WebM video", "video/webm", "webm");
}

async function finishRecording(rec, stream) {
  window.clearInterval(ui.recTimer);
  ui.recTimer = 0;
  const chunks = ui.recChunks.slice();
  const type = rec.mimeType || "video/webm";
  ui.recorder = null;
  ui.recStream = null;
  ui.recChunks = [];
  ui.recStopping = false;
  if (stream) stream.getTracks().forEach((track) => track.stop());
  updateRecordUi();

  if (fwAudio) fwAudio.stop();

  const blob = new Blob(chunks, { type });
  /* Debug/diagnostic hook used by the GUI test suite. */
  window.__lastRecording = { size: blob.size, type, chunks: chunks.length };
  if (!blob.size) {
    toast("Recording stopped — no data was captured", "error");
    return;
  }
  await saveRecording(blob, `sl6801-${recStamp()}.webm`);
}

async function startRecording() {
  if (ui.recorder) return;
  if (!recordSupported()) {
    toast("MediaRecorder / captureStream is unavailable in this browser", "error");
    return;
  }
  const st = ui.status;
  if (!st || st.state !== "running" || !st.has_frame) {
    toast("Start QEMU and wait for a frame before recording", "error");
    return;
  }

  let stream;
  try {
    stream = el.canvas.captureStream(24);
  } catch (err) {
    toast(`Record: ${err.message}`, "error");
    return;
  }

  /* Firmware audio: only when the Hardware Bay switch is ON. */
  let withAudio = false;
  const audioWanted = Boolean(st.audio && st.audio.enabled);
  if (audioWanted && fwAudio) {
    try {
      const track = await fwAudio.start();
      if (ui.recorder) {
        stream.getTracks().forEach((track) => track.stop());
        return;
      }
      if (track) {
        stream.addTrack(track);
        withAudio = true;
      } else {
        const note = (fwAudio.status() && fwAudio.status().error) || "unavailable";
        toast(`Audio: ${note} — recording video only`, "info");
      }
    } catch (err) {
      toast(`Audio: ${err.message || err} — recording video only`, "info");
    }
  }

  const mime = pickRecordMime(withAudio);
  let rec;
  try {
    const options = { videoBitsPerSecond: 2400000 };
    if (mime) options.mimeType = mime;
    rec = new MediaRecorder(stream, options);
  } catch (err) {
    stream.getTracks().forEach((track) => track.stop());
    toast(`Record: ${err.message}`, "error");
    return;
  }

  ui.recorder = rec;
  ui.recStream = stream;
  ui.recChunks = [];
  ui.recStartedAt = performance.now();
  ui.recStopping = false;

  rec.addEventListener("dataavailable", (ev) => {
    if (ev.data && ev.data.size) ui.recChunks.push(ev.data);
  });
  rec.addEventListener("stop", () => finishRecording(rec, stream));
  rec.addEventListener("error", (ev) => {
    const err = ev.error || ev;
    toast(`Recorder error: ${err.message || err.name || "unknown"}`, "error");
  });

  try {
    rec.start(250);
  } catch (err) {
    ui.recorder = null;
    ui.recStream = null;
    stream.getTracks().forEach((track) => track.stop());
    updateRecordUi();
    toast(`Record: ${err.message}`, "error");
    return;
  }

  window.clearInterval(ui.recTimer);
  ui.recTimer = window.setInterval(updateRecordUi, 500);
  updateRecordUi();
  toast(
    `Recording ${rec.mimeType || mime || "video/webm"}${withAudio ? " + firmware audio" : ""} at 24 fps`,
    "ok",
  );
}

function stopRecording(reason) {
  if (!ui.recorder || ui.recStopping) return;
  ui.recStopping = true;
  try {
    ui.recorder.stop();
  } catch (err) {
    const stream = ui.recStream;
    ui.recorder = null;
    ui.recStream = null;
    ui.recChunks = [];
    ui.recStopping = false;
    window.clearInterval(ui.recTimer);
    ui.recTimer = 0;
    if (stream) stream.getTracks().forEach((track) => track.stop());
    updateRecordUi();
    toast(`Stop recording: ${err.message}`, "error");
    return;
  }
  if (reason === "emulator stopped") toast("Emulator stopped — saving recording…", "info");
}

if (el.btnRec) {
  el.btnRec.addEventListener("click", () => {
    if (ui.recorder) stopRecording("user");
    else startRecording();
  });
  updateRecordUi();
}

/* ------------------------------------------------------------------ */
/* keys                                                                */
/* ------------------------------------------------------------------ */

const KEYMAP = {
  arrowup: "up",
  arrowdown: "down",
  arrowleft: "left",
  arrowright: "right",
  enter: "ok",
  escape: "back",
  m: "menu",
  "+": "vol_up",
  "=": "vol_up",
  "-": "vol_down",
  _: "vol_down",
  " ": "ok",
};

function keyElements(key) {
  return $$(`[data-key="${key}"]`);
}

async function sendKey(key, action) {
  try {
    const res = await api("/api/key", {
      method: "POST",
      body: JSON.stringify({ key, action }),
    });
    // POWER while DEVICE POWER is OFF re-arms the rail on the backend.
    // Apply that snapshot immediately so the POWER OFF overlay disappears
    // without waiting for the next status poll.
    if (res && res.switches && ui.status) {
      ui.status.switches = res.switches;
      syncSwitchesReal(res.switches);
      if (key === "power") {
        updateOverlay();
        // Wake also restores the backlight after the PMU release; refresh
        // once that settles so SLEEP does not linger until the next poll.
        window.setTimeout(refreshStatus, 550);
      }
    }
  } catch (err) {
    if (!ui.keyErrorShown) {
      ui.keyErrorShown = true;
      toast(`Key API: ${err.message}`, "error");
    }
  }
}

function keyDown(key) {
  if (!key || ui.held.has(key)) return;
  ui.held.add(key);
  keyElements(key).forEach((node) => node.classList.add("pressed"));
  sendKey(key, "down");
}

function keyUp(key) {
  if (!key || !ui.held.has(key)) return;
  ui.held.delete(key);
  keyElements(key).forEach((node) => node.classList.remove("pressed"));
  sendKey(key, "up");
}

$$("[data-key]").forEach((button) => {
  const key = button.dataset.key;
  button.addEventListener("pointerdown", (event) => {
    event.preventDefault();
    if (button.setPointerCapture) {
      try { button.setPointerCapture(event.pointerId); } catch { /* noop */ }
    }
    keyDown(key);
  });
  ["pointerup", "pointercancel", "lostpointercapture", "pointerleave"].forEach((name) => {
    button.addEventListener(name, () => keyUp(key));
  });
  button.addEventListener("contextmenu", (event) => event.preventDefault());
  // Keyboard activation (Enter/Space) produces a click with detail 0.
  button.addEventListener("click", (event) => {
    if (event.detail !== 0) return;
    keyDown(key);
    window.setTimeout(() => keyUp(key), 90);
  });
});

function typingTarget(target) {
  return target && target.closest && !!target.closest("input, textarea, select, [contenteditable]");
}

function activateTarget(target) {
  return target && target.closest && !!target.closest('button, a, [role="switch"]');
}

document.addEventListener("keydown", (event) => {
  if (typingTarget(event.target)) return;
  const key = KEYMAP[event.key.toLowerCase()] || KEYMAP[event.key];
  if (!key) return;
  // Let a focused button/link/switch receive Enter/Space natively.
  if ((event.key === "Enter" || event.key === " ") && activateTarget(event.target)) return;
  event.preventDefault();
  if (event.repeat) return;
  keyDown(key);
});

document.addEventListener("keyup", (event) => {
  if (typingTarget(event.target)) return;
  const key = KEYMAP[event.key.toLowerCase()] || KEYMAP[event.key];
  if (!key) return;
  if ((event.key === "Enter" || event.key === " ") && activateTarget(event.target)) return;
  event.preventDefault();
  keyUp(key);
});

window.addEventListener("blur", () => {
  Array.from(ui.held).forEach((key) => keyUp(key));
});

/* ------------------------------------------------------------------ */
/* hardware switches                                                   */
/* ------------------------------------------------------------------ */

function segValue(seg) {
  return seg.getAttribute("aria-checked") === "true";
}

function paintSeg(seg, on) {
  seg.setAttribute("aria-checked", String(on));
  $$("button", seg).forEach((button) => {
    button.classList.toggle("on", (button.dataset.val === "1") === on);
  });
}

async function setSdSwitch(value, seg) {
  const on = Boolean(value);
  const question = on
    ? "Insert the SD card?\n\nThe emulator will restart to apply the change."
    : "Remove the SD card?\n\nThe emulator will restart to apply the change.";
  if (!window.confirm(question)) {
    syncSwitchesReal(ui.status && ui.status.switches);
    toast(on ? "SD card not inserted — emulator not restarted" : "SD card stays inserted — emulator not restarted", "info");
    return;
  }
  el.hwSynced.textContent = "SYNCING";
  el.hwSynced.style.color = "var(--amber)";
  try {
    const res = await api("/api/switch", {
      method: "POST",
      body: JSON.stringify({ name: "sd_card", value: on }),
    });
    if (res.switches) {
      ui.status.switches = res.switches;
      syncSwitchesReal(res.switches);
    }
    updateSdPanel(ui.status || {});
    el.hwSynced.textContent = "SYNCED";
    el.hwSynced.style.color = "";
    toast(on ? "SD card inserted — restarting emulator…" : "SD card removed — restarting emulator…", "ok");
    await control("restart");
  } catch (err) {
    el.hwSynced.textContent = "SYNC ERR";
    el.hwSynced.style.color = "var(--magenta)";
    toast(`SD card: ${err.message}`, "error");
    refreshStatus();
  }
}

async function setSwitch(name, value, seg) {
  if (name === "sd_card") {
    await setSdSwitch(value, seg);
    return;
  }
  paintSeg(seg, Boolean(value));
  el.hwSynced.textContent = "SYNCING";
  el.hwSynced.style.color = "var(--amber)";
  try {
    const res = await api("/api/switch", {
      method: "POST",
      body: JSON.stringify({ name, value }),
    });
    if (res.switches) {
      ui.status.switches = res.switches;
      syncSwitchesReal(res.switches);
      if (name === "battery") updateBattery({ battery: batteryInfo(Number(value)) });
      if (name === "power") updateOverlay();
    }
    el.hwSynced.textContent = "SYNCED";
    el.hwSynced.style.color = "";
  } catch (err) {
    el.hwSynced.textContent = "SYNC ERR";
    el.hwSynced.style.color = "var(--magenta)";
    toast(`Switch '${name}': ${err.message}`, "error");
    refreshStatus();
  }
}

$$(".seg").forEach((seg) => {
  const name = seg.dataset.switch;
  $$("button", seg).forEach((button) => {
    button.addEventListener("click", (event) => {
      event.preventDefault();
      const value = button.dataset.val === "1";
      setSwitch(name, value, seg);
    });
  });
  seg.addEventListener("keydown", (event) => {
    if (event.key !== " " && event.key !== "Enter") return;
    event.preventDefault();
    const next = !segValue(seg);
    setSwitch(name, next, seg);
  });
});

/* Battery slider: live label, commit on change. */
function sliderTouched() {
  ui.sliderActive = true;
  window.clearTimeout(ui.sliderTimer);
  ui.sliderTimer = window.setTimeout(() => {
    ui.sliderActive = false;
  }, 900);
}

el.battSlider.addEventListener("input", () => {
  sliderTouched();
  const info = batteryInfo(Number(el.battSlider.value));
  el.battReadout.textContent = `${info.hex} · ${info.mv} mV · ${info.pct}%`;
});

el.battSlider.addEventListener("change", async () => {
  sliderTouched();
  const code = Number(el.battSlider.value);
  const info = batteryInfo(code);
  el.battReadout.textContent = `${info.hex} · ${info.mv} mV · ${info.pct}%`;
  try {
    await api("/api/switch", {
      method: "POST",
      body: JSON.stringify({ name: "battery", value: code }),
    });
    el.hwSynced.textContent = "SYNCED";
    el.hwSynced.style.color = "";
  } catch (err) {
    toast(`Battery: ${err.message}`, "error");
  }
});

/* Backlight slider: live preview, commit on change; firmware wins when idle. */
function backlightTouched() {
  ui.blActive = true;
  window.clearTimeout(ui.blTimer);
  ui.blTimer = window.setTimeout(() => {
    ui.blActive = false;
  }, 900);
}

el.blSlider.addEventListener("input", () => {
  backlightTouched();
  const level = Math.max(0, Math.min(100, Number(el.blSlider.value) || 0));
  el.blReadout.textContent = `${level}% · ${level > 0 ? "ON" : "OFF"}`;
  setScreenBrightness(level);
});

el.blSlider.addEventListener("change", async () => {
  backlightTouched();
  const level = Math.max(0, Math.min(100, Number(el.blSlider.value) || 0));
  el.blReadout.textContent = `${level}% · ${level > 0 ? "ON" : "OFF"}`;
  setScreenBrightness(level);
  try {
    const res = await api("/api/switch", {
      method: "POST",
      body: JSON.stringify({ name: "backlight", value: level }),
    });
    if (res.switches) ui.status.switches = res.switches;
    if (ui.status) {
      ui.status.backlight = {
        level: Number(res.level ?? level),
        on: res.on !== undefined ? Boolean(res.on) : level > 0,
      };
    }
    el.hwSynced.textContent = "SYNCED";
    el.hwSynced.style.color = "";
  } catch (err) {
    toast(`Backlight: ${err.message}`, "error");
  }
});

/* Volume slider: live label, commit on change; firmware wins when idle. */
function volumeTouched() {
  ui.volActive = true;
  window.clearTimeout(ui.volTimer);
  ui.volTimer = window.setTimeout(() => {
    ui.volActive = false;
    if (ui.status) updateVolume(ui.status);
  }, 900);
}

if (el.volRange) {
  el.volRange.addEventListener("input", () => {
    volumeTouched();
    const level = Math.max(0, Math.min(100, Number(el.volRange.value) || 0));
    if (el.volReadout) el.volReadout.textContent = level === 0 ? "MUTE" : `${level}%`;
  });

  el.volRange.addEventListener("change", async () => {
    volumeTouched();
    const level = Math.max(0, Math.min(100, Number(el.volRange.value) || 0));
    if (el.volReadout) el.volReadout.textContent = level === 0 ? "MUTE" : `${level}%`;
    try {
      const res = await api("/api/switch", {
        method: "POST",
        body: JSON.stringify({ name: "volume", value: level }),
      });
      if (res.switches) ui.status.switches = res.switches;
      const applied = Number(res.volume ?? level);
      if (el.volRange) el.volRange.value = String(applied);
      if (el.volReadout) el.volReadout.textContent = applied === 0 ? "MUTE" : `${applied}%`;
      if (ui.status) {
        ui.status.audio = Object.assign({}, ui.status.audio, { volume: applied });
      }
      el.hwSynced.textContent = "SYNCED";
      el.hwSynced.style.color = "";
    } catch (err) {
      toast(`Volume: ${err.message}`, "error");
    }
  });
}

el.rtcInput.addEventListener("input", () => {
  ui.rtcDirty = true;
});

el.rtcApply.addEventListener("click", async () => {
  const raw = el.rtcInput.value.trim();
  if (!raw) {
    toast("RTC value is empty", "error");
    return;
  }
  const value = raw.replace(" ", "T");
  const normalised = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}$/.test(value) ? `${value}:00` : value;
  try {
    const res = await api("/api/switch", {
      method: "POST",
      body: JSON.stringify({ name: "rtc", value: normalised }),
    });
    ui.rtcDirty = false;
    if (res.switches) {
      ui.status.switches = res.switches;
      el.rtcInput.value = String(res.switches.rtc).replace("T", " ");
    }
    toast(`RTC override set: ${normalised.replace("T", " ")} (TODO HW)`, "ok");
  } catch (err) {
    toast(`RTC: ${err.message}`, "error");
  }
});

/* ------------------------------------------------------------------ */
/* boot                                                                */
/* ------------------------------------------------------------------ */

updateClock();
window.setInterval(updateClock, 1000);
seedLogs();
refreshStatus();
window.setInterval(refreshStatus, 1000);
frameTick();

/* ------------------------------------------------------------------ */
/* collapsible panels (hardware bay + telemetry/log)                   */
/* ------------------------------------------------------------------ */

document.querySelectorAll(".panel-toggle").forEach((btn) => {
  btn.addEventListener("click", () => {
    const panel = btn.closest(".panel");
    if (!panel) return;
    const collapsed = panel.classList.toggle("is-collapsed");
    btn.textContent = collapsed ? "+" : "−";
    btn.setAttribute("aria-expanded", String(!collapsed));
    if (!collapsed && panel.classList.contains("bottom-panel")) {
      /* The log was seeded while hidden; jump to the newest line now. */
      requestAnimationFrame(() => {
        el.log.scrollTop = el.log.scrollHeight;
      });
    }
  });
});

/* ------------------------------------------------------------------ */
/* firmware drag & drop                                                */
/* ------------------------------------------------------------------ */

const dropOverlay = $("#drop-overlay");

function dragHasFiles(ev) {
  const dt = ev.dataTransfer;
  if (!dt) return false;
  try {
    return Array.from(dt.types || []).includes("Files");
  } catch (_) {
    return false;
  }
}

async function uploadFirmware(file) {
  if (!file) return;
  if (file.size > 16 * 1024 * 1024) {
    toast("firmware too large (max 16 MiB)", "error");
    return;
  }
  toast(`Uploading ${file.name}…`, "info");
  try {
    const buf = await file.arrayBuffer();
    const res = await fetch("/api/firmware", {
      method: "POST",
      headers: {
        "Content-Type": "application/octet-stream",
        "X-Filename": encodeURIComponent(file.name),
      },
      body: buf,
    });
    const data = await res.json().catch(() => ({}));
    if (!res.ok || data.ok === false) {
      throw new Error(data.error || `HTTP ${res.status}`);
    }
    toast(`Loaded ${file.name} — rebooting`, "ok");
    refreshStatus();
    refreshDumps();
  } catch (err) {
    toast(`firmware: ${err.message}`, "error");
  }
}

/* --- first-run dump picker ------------------------------------------ */

const dumpEl = {
  modal: $("#dump-modal"),
  start: $("#dump-start"),
  later: $("#dump-later"),
  drop: $("#dump-drop"),
  flashState: $("#dump-flash-state"),
  romState: $("#dump-rom-state"),
};
let dumpDismissed = false;

function dumpRow(kind) {
  return dumpEl.modal
    ? dumpEl.modal.querySelector(`[data-dump-kind="${kind}"]`)
    : null;
}

function setDumpRow(kind, info) {
  const row = dumpRow(kind);
  if (!row) return;
  const state = kind === "flash" ? dumpEl.flashState : dumpEl.romState;
  row.classList.toggle("is-ready", Boolean(info && info.ok));
  if (state) {
    if (info && info.ok) {
      state.textContent = `READY · ${info.size.toLocaleString("en-US")} B`;
    } else {
      state.textContent = "MISSING";
    }
  }
}

async function refreshDumps() {
  if (!dumpEl.modal) return;
  try {
    const res = await fetch("/api/dumps", { cache: "no-store" });
    const data = await res.json();
    setDumpRow("flash", data.flash);
    setDumpRow("rom", data.rom);
    const ready = Boolean(data.flash && data.flash.ok && data.rom && data.rom.ok);
    if (dumpEl.start) dumpEl.start.disabled = !ready;
    if (ready) {
      dumpEl.modal.hidden = true;
    } else if (!dumpDismissed) {
      dumpEl.modal.hidden = false;
      // Keep the modal above the rest of the console on first run.
      requestAnimationFrame(() => dumpEl.start && dumpEl.start.focus());
    }
  } catch (_) {
    /* backend not up yet: the modal will retry on the next status poll */
  }
}

async function uploadDumpFile(file) {
  if (!file) return false;
  const name = (file.name || "").toLowerCase();
  if (file.size > 16 * 1024 * 1024) {
    toast(`${file.name}: too large`, "error");
    return false;
  }
  toast(`Loading ${file.name}…`, "info");
  try {
    const buf = await file.arrayBuffer();
    const res = await fetch("/api/firmware", {
      method: "POST",
      headers: {
        "Content-Type": "application/octet-stream",
        "X-Filename": encodeURIComponent(file.name),
      },
      body: buf,
    });
    const data = await res.json().catch(() => ({}));
    if (!res.ok || data.ok === false) {
      throw new Error(data.error || `HTTP ${res.status}`);
    }
    if (name.endsWith(".rom") || name.includes("rom")) {
      toast(`${file.name}: mask ROM loaded`, "ok");
    } else {
      toast(`${file.name}: flash loaded`, "ok");
    }
    await refreshDumps();
    return true;
  } catch (err) {
    toast(`${file.name}: ${err.message}`, "error");
    return false;
  }
}

if (dumpEl.modal) {
  for (const kind of ["flash", "rom"]) {
    const row = dumpRow(kind);
    if (!row) continue;
    const input = document.createElement("input");
    input.type = "file";
    input.accept = ".bin,application/octet-stream";
    input.hidden = true;
    document.body.appendChild(input);
    input.addEventListener("change", async () => {
      const file = input.files && input.files[0];
      input.value = "";
      if (file) await uploadDumpFile(file);
    });
    row.addEventListener("click", () => input.click());
  }
  if (dumpEl.later) {
    dumpEl.later.addEventListener("click", () => {
      dumpDismissed = true;
      dumpEl.modal.hidden = true;
    });
  }
  if (dumpEl.start) {
    dumpEl.start.addEventListener("click", () => {
      dumpEl.modal.hidden = true;
      control("start");
    });
  }
  if (dumpEl.drop) {
    const stop = (ev) => { ev.preventDefault(); ev.stopPropagation(); };
    dumpEl.drop.addEventListener("dragenter", (ev) => {
      if (!dragHasFiles(ev)) return;
      stop(ev);
      dumpEl.drop.classList.add("is-over");
    });
    dumpEl.drop.addEventListener("dragover", (ev) => {
      if (!dragHasFiles(ev)) return;
      stop(ev);
      ev.dataTransfer.dropEffect = "copy";
      dumpEl.drop.classList.add("is-over");
    });
    dumpEl.drop.addEventListener("dragleave", () => {
      dumpEl.drop.classList.remove("is-over");
    });
    dumpEl.drop.addEventListener("drop", async (ev) => {
      if (!dragHasFiles(ev)) return;
      stop(ev);
      dumpEl.drop.classList.remove("is-over");
      const files = Array.from(ev.dataTransfer.files || []);
      for (const file of files) await uploadDumpFile(file);
    });
  }
}

refreshDumps();

if (dropOverlay) {
  let dragDepth = 0;
  // The SD card panel handles its own drop target; never flash the firmware
  // overlay or upload a card file as a firmware image.
  const insideSdPanel = (ev) => {
    const t = ev.target;
    return Boolean(t && t.closest && t.closest("#sd-panel"));
  };
  window.addEventListener("dragenter", (ev) => {
    if (!dragHasFiles(ev)) return;
    if (insideSdPanel(ev)) {
      dragDepth = 0;
      dropOverlay.hidden = true;
      return;
    }
    ev.preventDefault();
    dragDepth += 1;
    dropOverlay.hidden = false;
  });
  window.addEventListener("dragover", (ev) => {
    if (!dragHasFiles(ev)) return;
    if (insideSdPanel(ev)) {
      dropOverlay.hidden = true;
      return;
    }
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = "copy";
  });
  window.addEventListener("dragleave", (ev) => {
    if (!dragHasFiles(ev)) return;
    if (insideSdPanel(ev)) return;
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) dropOverlay.hidden = true;
  });
  window.addEventListener("drop", (ev) => {
    if (!dragHasFiles(ev)) return;
    if (insideSdPanel(ev)) return;
    ev.preventDefault();
    dragDepth = 0;
    dropOverlay.hidden = true;
    const files = ev.dataTransfer
      ? Array.from(ev.dataTransfer.files || [])
      : [];
    for (const file of files) uploadFirmware(file);
  });
}

/* ------------------------------------------------------------------ */
/* virtual SD card                                                     */
/* ------------------------------------------------------------------ */

const sdEl = {
  panel: $("#sd-panel"),
  status: $("#sd-status"),
  statusText: $("#sd-status-text"),
  hint: $("#sd-hint"),
  used: $("#sd-used"),
  usage: $("#sd-usage"),
  cluster: $("#sd-cluster"),
  meter: $("#sd-meter"),
  fill: $("#sd-meter-fill"),
  crumbs: $("#sd-crumbs"),
  list: $("#sd-list"),
  empty: $("#sd-empty"),
  dropzone: $("#sd-dropzone"),
  up: $("#sd-up"),
  refresh: $("#sd-refresh"),
  mkdir: $("#sd-mkdir"),
  format: $("#sd-format"),
  download: $("#sd-download"),
};

const SD_POLL_MS = 2500;

function sdDateLabel(value) {
  if (!value) return "—";
  const d = new Date(value);
  if (Number.isNaN(d.getTime())) {
    return String(value).replace("T", " ").slice(0, 16);
  }
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
}

function sdParentPath(path) {
  const parts = String(path || "/").split("/").filter(Boolean);
  parts.pop();
  return `/${parts.join("/")}`;
}

function updateSdPanel(st) {
  if (!sdEl.panel) return;
  const on = Boolean(st && st.switches && st.switches.sd_card);
  sdEl.panel.hidden = !on;
  if (on && !sdState.data && !sdState.requesting) loadSd({ quiet: true });
}

function updateSdControls() {
  if (!sdEl.up) return;
  const busy = sdState.actionBusy || sdState.uploading;
  // The image is a host-side file: file management stays available even
  // when the card is ejected.  Changes simply reach the firmware after the
  // next QEMU start.
  sdEl.up.disabled = busy || sdState.path === "/";
  sdEl.refresh.disabled = busy;
  sdEl.mkdir.disabled = busy;
  sdEl.format.disabled = busy;
  if (sdEl.download) {
    sdEl.download.hidden = false;
    sdEl.download.classList.remove("is-disabled");
  }
}

function renderSdMeter(stats) {
  const s = stats || {};
  const capacity = Number(s.capacity) || 0;
  const usedRaw = Number(s.used);
  const freeRaw = Number(s.free);
  const used = Number.isFinite(usedRaw) && usedRaw >= 0 ? usedRaw : 0;
  const free = Number.isFinite(freeRaw) && freeRaw >= 0 ? freeRaw : 0;
  const cluster = Number(s.cluster_size) || 0;
  const ratio = capacity > 0 ? Math.max(0, Math.min(1, used / capacity)) : 0;
  const percent = ratio * 100;

  sdEl.meter.classList.toggle("is-ejected", !sdState.attached);
  sdEl.fill.style.width = `${percent.toFixed(1)}%`;
  sdEl.used.textContent = capacity > 0
    ? `${percent > 0 && percent < 10 ? percent.toFixed(1) : Math.round(percent)}%`
    : "—";
  sdEl.usage.textContent = capacity > 0
    ? `${fmtBytes(used)} / ${fmtBytes(capacity)} · ${fmtBytes(free)} free`
    : "— / — · — free";
  sdEl.cluster.textContent = cluster > 0 ? `cluster ${fmtBytes(cluster)}` : "cluster —";
}

function renderSdCrumbs() {
  const frag = document.createDocumentFragment();
  const parts = String(sdState.path || "/").split("/").filter(Boolean);

  const root = document.createElement("button");
  root.type = "button";
  root.className = "sd-crumb";
  root.dataset.path = "/";
  root.textContent = "/";
  if (!parts.length) root.classList.add("is-current");
  frag.append(root);

  let acc = "";
  parts.forEach((part) => {
    acc += `/${part}`;
    const sep = document.createElement("span");
    sep.className = "sd-crumb-sep";
    sep.textContent = "/";
    frag.append(sep);

    const crumb = document.createElement("button");
    crumb.type = "button";
    crumb.className = "sd-crumb";
    crumb.dataset.path = acc;
    crumb.textContent = part;
    if (acc === sdState.path) crumb.classList.add("is-current");
    frag.append(crumb);
  });

  sdEl.crumbs.replaceChildren(frag);
  sdEl.crumbs.scrollLeft = sdEl.crumbs.scrollWidth;
}

function renderSdEntries(entries) {
  const frag = document.createDocumentFragment();
  const list = Array.isArray(entries)
    ? entries.filter((entry) => entry && entry.name && entry.name !== "." && entry.name !== "..")
    : [];

  list.forEach((entry) => {
    const isDir = Boolean(entry.is_dir);
    const row = document.createElement("div");
    row.className = `sd-row ${isDir ? "is-dir" : "is-file"}`;
    row.dataset.path = entry.path || (sdState.path === "/" ? `/${entry.name}` : `${sdState.path}/${entry.name}`);
    row.dataset.name = entry.name;
    row.dataset.dir = isDir ? "1" : "0";
    row.setAttribute("role", "listitem");
    row.title = isDir ? `Open ${entry.name}` : entry.name;

    const icon = document.createElement("span");
    icon.className = "sd-ico";
    icon.setAttribute("aria-hidden", "true");
    icon.textContent = isDir ? "▸" : "▤";

    const cell = document.createElement("div");
    cell.className = "sd-name-cell";
    let name;
    if (isDir) {
      name = document.createElement("button");
      name.type = "button";
      name.className = "sd-name";
    } else {
      name = document.createElement("span");
      name.className = "sd-name";
    }
    name.textContent = entry.name;
    const sub = document.createElement("span");
    sub.className = "sd-sub";
    sub.textContent = `modified ${sdDateLabel(entry.mtime_iso)}`;
    cell.append(name, sub);

    const size = document.createElement("span");
    size.className = "sd-size";
    size.textContent = isDir ? "—" : fmtBytes(Math.max(0, Number(entry.size) || 0));

    const date = document.createElement("span");
    date.className = "sd-date";
    date.textContent = sdDateLabel(entry.mtime_iso);

    const del = document.createElement("button");
    del.type = "button";
    del.className = "sd-del";
    del.title = `Delete ${entry.name}`;
    del.setAttribute("aria-label", `Delete ${entry.name}`);
    del.innerHTML = '<svg aria-hidden="true" fill="none" viewBox="0 0 24 24"><path d="M4 7h16M9 7V4h6v3m-8 0 1 13h8l1-13M10 11v5m4-5v5" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.7"></path></svg>';

    row.append(icon, cell, size, date, del);
    frag.append(row);
  });

  sdEl.list.replaceChildren(frag);
  sdEl.empty.hidden = list.length > 0;
  if (!list.length) {
    sdEl.empty.textContent = sdState.switched
      ? "EMPTY FOLDER · DROP FILES TO UPLOAD"
      : "EMPTY FOLDER · DROP FILES TO UPLOAD (applies after emulator restart)";
  }
}

function renderSd() {
  const data = sdState.data || {};
  const attached = Boolean(data.attached);
  const switched = data.switch !== undefined ? Boolean(data.switch) : attached;
  const pending = switched && !attached;
  sdState.attached = attached;
  sdState.switched = switched;
  if (typeof data.path === "string" && data.path.startsWith("/")) sdState.path = data.path;

  sdEl.status.dataset.attached = attached ? "true" : pending ? "pending" : "false";
  sdEl.statusText.textContent = attached
    ? "ATTACHED"
    : pending
      ? "PENDING RESTART"
      : "EJECTED";

  const imageName = data.image ? String(data.image).split(/[\\/]/).pop() : "";
  sdEl.hint.hidden = false;
  sdEl.hint.classList.toggle("is-warn", !attached);
  if (attached) {
    sdEl.hint.textContent = imageName
      ? `image: ${imageName} · mounted at ${sdState.path}`
      : `mounted at ${sdState.path}`;
  } else if (pending) {
    sdEl.hint.textContent = "restart the emulator to attach the card";
  } else {
    sdEl.hint.textContent = "detached · turn on SD CARD and restart the emulator to attach";
  }

  renderSdMeter(data.stats);
  renderSdCrumbs();
  renderSdEntries(data.entries);
  updateSdControls();
}

function renderSdFailure(message) {
  sdEl.status.dataset.attached = "error";
  sdEl.statusText.textContent = "LINK DOWN";
  sdEl.hint.hidden = false;
  sdEl.hint.classList.add("is-warn");
  sdEl.hint.textContent = message ? `SD API: ${message}` : "SD API unavailable";
  renderSdMeter(null);
  renderSdCrumbs();
  sdEl.list.replaceChildren();
  sdEl.empty.hidden = false;
  sdEl.empty.textContent = "SD API UNAVAILABLE";
  updateSdControls();
}

async function fetchSd(path) {
  const res = await fetch(`/api/sd?path=${encodeURIComponent(path)}`, { cache: "no-store" });
  let data = {};
  try {
    data = await res.json();
  } catch {
    data = {};
  }
  if (!res.ok) {
    const err = new Error(data.error || `HTTP ${res.status}`);
    err.status = res.status;
    throw err;
  }
  return data;
}

async function loadSd(options = {}) {
  if (sdState.requesting && options.quiet) return;
  const seq = (sdState.loadSeq || 0) + 1;
  sdState.loadSeq = seq;
  const targetPath = sdState.path || "/";
  if (sdState.requesting) {
    const pending = sdState.loadPromise;
    if (pending) await pending;
  }
  if (seq !== sdState.loadSeq) return;
  if (sdState.requesting) return;
  sdState.requesting = true;
  let finishLoad = null;
  sdState.loadPromise = new Promise((resolve) => {
    finishLoad = resolve;
  });
  try {
    let data;
    try {
      data = await fetchSd(targetPath);
    } catch (err) {
      if (targetPath !== "/" && (err.status === 404 || /not found|no such/i.test(err.message))) {
        if (seq !== sdState.loadSeq) return;
        sdState.path = "/";
        data = await fetchSd("/");
      } else {
        throw err;
      }
    }
    if (seq !== sdState.loadSeq) return;
    sdState.data = data;
    sdState.lastFetch = Date.now();
    sdState.lastError = "";
    sdState.errorShown = false;
    renderSd();
    if (options.toastOk) toast("SD card refreshed", "ok");
  } catch (err) {
    if (seq !== sdState.loadSeq) return;
    sdState.lastFetch = Date.now();
    sdState.lastError = err.message || "unavailable";
    const detached = /not attached|ejected|no card|card is off|sd card is (?:off|ejected)/i.test(sdState.lastError);
    if (detached) {
      sdState.data = { ok: true, attached: false, path: sdState.path, parent: null, entries: [], stats: null };
      sdState.errorShown = false;
      renderSd();
      return;
    }
    sdState.attached = false;
    renderSdFailure(sdState.lastError);
    if (!options.quiet && !sdState.errorShown) {
      sdState.errorShown = true;
      toast(`SD card: ${sdState.lastError}`, "error");
    }
  } finally {
    sdState.requesting = false;
    sdState.loadPromise = null;
    if (finishLoad) finishLoad();
  }
}

function maybeRefreshSd() {
  if (document.hidden) return;
  if (!sdEl.panel || sdEl.panel.hidden) return;
  if (sdState.requesting || sdState.actionBusy || sdState.uploading) return;
  if (Date.now() - sdState.lastFetch < SD_POLL_MS) return;
  loadSd({ quiet: true });
}

async function sdPost(url, payload) {
  const res = await fetch(url, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(payload),
  });
  let data = {};
  try {
    data = await res.json();
  } catch {
    data = {};
  }
  if (!res.ok || data.ok === false) throw new Error(data.error || `HTTP ${res.status}`);
  return data;
}

async function sdRun(fn) {
  if (sdState.actionBusy || sdState.uploading) return;
  sdState.actionBusy = true;
  updateSdControls();
  try {
    await fn();
  } catch (err) {
    toast(`SD card: ${err.message || err}`, "error");
  } finally {
    sdState.actionBusy = false;
    updateSdControls();
  }
}

function openSdDir(path) {
  if (!path || path === sdState.path) return;
  if (sdState.actionBusy || sdState.uploading) return;
  sdState.path = path;
  renderSdCrumbs();
  updateSdControls();
  loadSd();
}

function sdGoUp() {
  if (!sdState.switched) return;
  const data = sdState.data || {};
  const parent = typeof data.parent === "string" ? data.parent : sdParentPath(sdState.path);
  openSdDir(parent || "/");
}

async function sdCreateFolder() {
  if (!sdState.switched) {
    toast("SD card is ejected — turn it on and restart QEMU", "error");
    return;
  }
  const raw = window.prompt("New folder name", "NEWFOLDER");
  if (raw === null) return;
  const name = raw.trim();
  if (!name) {
    toast("Folder name is empty", "error");
    return;
  }
  if (name === "." || name === ".." || /[\\/:*?"<>|]/.test(name)) {
    toast("Invalid folder name", "error");
    return;
  }
  await sdRun(async () => {
    await sdPost("/api/sd/mkdir", { path: sdState.path, name });
    await loadSd({ quiet: true });
    toast(`Folder created: ${name}`, "ok");
  });
}

async function sdDeleteEntry(name) {
  if (!sdState.switched || !name) return;
  if (!window.confirm(`Delete "${name}" from the SD card?`)) return;
  await sdRun(async () => {
    await sdPost("/api/sd/delete", { path: sdState.path, name });
    await loadSd({ quiet: true });
    toast(`Deleted ${name}`, "ok");
  });
}

async function sdFormatCard() {
  if (!sdState.switched) {
    toast("SD card is ejected — turn it on and restart QEMU", "error");
    return;
  }
  if (!window.confirm("Format the virtual SD card? ALL files will be deleted.")) return;
  await sdRun(async () => {
    await sdPost("/api/sd/format", {});
    sdState.path = "/";
    await loadSd({ quiet: true });
    toast("SD card formatted", "ok");
  });
}

async function uploadSdFiles(fileList) {
  if (!sdState.switched) {
    toast("SD card is ejected — turn it on and restart QEMU", "error");
    return;
  }
  if (sdState.actionBusy || sdState.uploading) return;
  const files = Array.from(fileList || []).filter(Boolean);
  if (!files.length) return;

  sdState.uploading = true;
  updateSdControls();
  const errors = [];
  let uploaded = 0;
  try {
    for (let i = 0; i < files.length; i += 1) {
      const file = files[i];
      toast(`Uploading ${i + 1}/${files.length}: ${file.name}`, "info");
      try {
        const query = new URLSearchParams({ path: sdState.path, name: file.name });
        const res = await fetch(`/api/sd/upload?${query.toString()}`, {
          method: "POST",
          headers: { "Content-Type": "application/octet-stream" },
          body: await file.arrayBuffer(),
        });
        let data = {};
        try {
          data = await res.json();
        } catch {
          data = {};
        }
        if (!res.ok || data.ok === false) throw new Error(data.error || `HTTP ${res.status}`);
        uploaded += 1;
      } catch (err) {
        errors.push(`${file.name}: ${err.message || err}`);
      }
    }
  } finally {
    sdState.uploading = false;
  }

  await loadSd({ quiet: true });
  updateSdControls();
  if (errors.length) {
    const extra = errors.length > 1 ? ` (+${errors.length - 1} more)` : "";
    toast(`Upload failed: ${errors[0]}${extra}`, "error");
  } else {
    toast(`Uploaded ${uploaded} file${uploaded === 1 ? "" : "s"} to ${sdState.path}`, "ok");
  }
}

if (sdEl.panel) {
  const sdHasFiles = (ev) => {
    const dt = ev.dataTransfer;
    if (!dt) return false;
    try {
      return Array.from(dt.types || []).includes("Files");
    } catch (_) {
      return false;
    }
  };

  const setSdDrag = (on) => {
    sdEl.panel.classList.toggle("is-drag", on);
    sdEl.dropzone.classList.toggle("is-drag", on);
  };

  sdEl.panel.addEventListener("dragenter", (ev) => {
    if (!sdHasFiles(ev)) return;
    ev.preventDefault();
    ev.stopPropagation();
    setSdDrag(true);
    if (dropOverlay) dropOverlay.hidden = true;
  });

  sdEl.panel.addEventListener("dragover", (ev) => {
    if (!sdHasFiles(ev)) return;
    ev.preventDefault();
    ev.stopPropagation();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = "copy";
  });

  sdEl.panel.addEventListener("dragleave", (ev) => {
    if (!sdHasFiles(ev)) return;
    ev.stopPropagation();
    const to = ev.relatedTarget;
    if (to && sdEl.panel.contains(to)) return;
    setSdDrag(false);
  });

  sdEl.panel.addEventListener("drop", (ev) => {
    if (!sdHasFiles(ev)) return;
    ev.preventDefault();
    ev.stopPropagation();
    setSdDrag(false);
    if (dropOverlay) dropOverlay.hidden = true;
    const files = ev.dataTransfer ? ev.dataTransfer.files : null;
    uploadSdFiles(files);
  });

  sdEl.crumbs.addEventListener("click", (ev) => {
    const crumb = ev.target.closest(".sd-crumb");
    if (!crumb) return;
    openSdDir(crumb.dataset.path || "/");
  });

  sdEl.list.addEventListener("click", (ev) => {
    const del = ev.target.closest(".sd-del");
    if (del) {
      ev.preventDefault();
      ev.stopPropagation();
      const row = del.closest(".sd-row");
      if (row) sdDeleteEntry(row.dataset.name);
      return;
    }
    const row = ev.target.closest(".sd-row");
    if (!row || row.dataset.dir !== "1") return;
    openSdDir(row.dataset.path);
  });

  sdEl.up.addEventListener("click", sdGoUp);
  sdEl.refresh.addEventListener("click", () => loadSd({ toastOk: true }));
  sdEl.mkdir.addEventListener("click", sdCreateFolder);
  sdEl.format.addEventListener("click", sdFormatCard);
}

loadSd({ quiet: true });

/* ------------------------------------------------------------------ */
/* touch injection (pointer → /api/touch)                              */
/* ------------------------------------------------------------------ */

const screenCanvas = $("#screen");
const screenFrame = screenCanvas ? screenCanvas.closest(".screen-frame") : null;
const touchDot = $("#touch-dot");
let touching = false;
let lastMoveAt = 0;

/* Integer scaling: choose the largest k for which 128k x 160k still fits
   the padded bezel.  The drawing buffer stays 128x160; CSS only applies the
   integer multiplier, so every device pixel is a k x k square. */
function fitDeviceScreen() {
  if (!screenCanvas || !screenFrame) return;
  const cs = window.getComputedStyle(screenFrame);
  const padX = parseFloat(cs.paddingLeft) + parseFloat(cs.paddingRight);
  const padY = parseFloat(cs.paddingTop) + parseFloat(cs.paddingBottom);
  const availW = screenFrame.clientWidth - padX;
  const availH = screenFrame.clientHeight - padY;
  if (availW <= 0 || availH <= 0) return;
  let k = Math.floor(Math.min(availW / 128, availH / 160));
  if (!Number.isFinite(k) || k < 1) k = 1;
  if (screenCanvas.dataset.scale === String(k)) return;
  screenCanvas.dataset.scale = String(k);
  screenCanvas.style.width = `${128 * k}px`;
  screenCanvas.style.height = `${160 * k}px`;
}

fitDeviceScreen();
requestAnimationFrame(fitDeviceScreen);
window.addEventListener("load", fitDeviceScreen);
window.addEventListener("resize", fitDeviceScreen);
if (typeof ResizeObserver === "function") {
  new ResizeObserver(fitDeviceScreen).observe(screenFrame);
}

function screenPoint(ev) {
  const r = screenCanvas.getBoundingClientRect();
  const scale = Math.min(r.width / 128, r.height / 160) || 1;
  const dw = 128 * scale;
  const dh = 160 * scale;
  const x0 = r.left + (r.width - dw) / 2;
  const y0 = r.top + (r.height - dh) / 2;
  const x = Math.floor((ev.clientX - x0) / scale);
  const y = Math.floor((ev.clientY - y0) / scale);
  return {
    x: Math.max(0, Math.min(127, x)),
    y: Math.max(0, Math.min(159, y)),
    scale,
    x0,
    y0,
  };
}

function showTouchDot(p) {
  if (!touchDot || !screenFrame) return;
  const fr = screenFrame.getBoundingClientRect();
  const left = p.x0 - fr.left + (p.x + 0.5) * p.scale;
  const top = p.y0 - fr.top + (p.y + 0.5) * p.scale;
  touchDot.style.left = `${left}px`;
  touchDot.style.top = `${top}px`;
  touchDot.hidden = false;
}

async function sendTouch(x, y, action) {
  try {
    await fetch("/api/touch", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ x, y, action }),
    });
  } catch (_) {
    /* ignore */
  }
}

if (screenCanvas) {
  screenCanvas.addEventListener("pointerdown", (ev) => {
    ev.preventDefault();
    touching = true;
    try {
      screenCanvas.setPointerCapture(ev.pointerId);
    } catch (_) {
      /* ignore */
    }
    const p = screenPoint(ev);
    showTouchDot(p);
    sendTouch(p.x, p.y, "down");
  });

  screenCanvas.addEventListener("pointermove", (ev) => {
    if (!touching) return;
    const p = screenPoint(ev);
    showTouchDot(p);
    const now = performance.now();
    if (now - lastMoveAt > 33) {
      lastMoveAt = now;
      sendTouch(p.x, p.y, "move");
    }
  });

  const endTouch = (ev) => {
    if (!touching) return;
    touching = false;
    const p = screenPoint(ev);
    showTouchDot(p);
    sendTouch(p.x, p.y, "up");
    window.setTimeout(() => {
      if (!touching && touchDot) touchDot.hidden = true;
    }, 260);
  };

  screenCanvas.addEventListener("pointerup", endTouch);
  screenCanvas.addEventListener("pointercancel", endTouch);
  screenCanvas.addEventListener("pointerleave", (ev) => {
    if (touching) endTouch(ev);
  });
}

/* ------------------------------------------------------------------ */
/* live chips: header on desktop, telemetry on mobile                  */
/* ------------------------------------------------------------------ */

const liveChips = $("#live-chips");
const topChipsSlot = $("#top-chips");
const telemetryChipsSlot = $("#telemetry-chips-slot");
const chipsMq = window.matchMedia("(max-width: 1180px)");

function placeLiveChips() {
  if (!liveChips) return;
  const target = chipsMq.matches ? telemetryChipsSlot : topChipsSlot;
  if (target && liveChips.parentElement !== target) {
    target.appendChild(liveChips);
  }
}

if (liveChips && topChipsSlot && telemetryChipsSlot) {
  if (typeof chipsMq.addEventListener === "function") {
    chipsMq.addEventListener("change", placeLiveChips);
  }
  placeLiveChips();
}

/* ------------------------------------------------------------------ */
/* save system log                                                     */
/* ------------------------------------------------------------------ */

function fileStamp() {
  return new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
}

async function saveTextFile(text, name) {
  if (window.showSaveFilePicker) {
    try {
      const handle = await window.showSaveFilePicker({
        suggestedName: name,
        types: [
          { description: "Log file", accept: { "text/plain": [".log", ".txt"] } },
        ],
      });
      const writable = await handle.createWritable();
      await writable.write(text);
      await writable.close();
      toast(`Saved ${name}`, "ok");
      return;
    } catch (err) {
      if (err && err.name === "AbortError") return;
      /* fall through to download */
    }
  }
  const blob = new Blob([text], { type: "text/plain" });
  const a = document.createElement("a");
  a.href = URL.createObjectURL(blob);
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  window.setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  toast(`Downloaded ${name}`, "ok");
}

const saveLogBtn = $("#btn-save-log");
if (saveLogBtn) {
  saveLogBtn.addEventListener("click", async () => {
    try {
      const res = await fetch("/api/log");
      const data = await res.json();
      const lines = (data.logs || []).map((l) => {
        const tag = String(l.tag || "").padEnd(5);
        return `[${l.clock || "--:--:--"}] ${tag} ${l.message || ""}`;
      });
      await saveTextFile(lines.join("\n") + "\n", `sl6801-log-${fileStamp()}.log`);
    } catch (err) {
      toast(`log: ${err.message}`, "error");
    }
  });
}

const logBottomBtn = $("#btn-log-bottom");
if (logBottomBtn) {
  logBottomBtn.addEventListener("click", () => {
    el.log.scrollTop = el.log.scrollHeight;
  });
}
