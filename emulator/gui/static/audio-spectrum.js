/* Firmware PCM spectrum analyser for the Telemetry panel.
 *
 * Taps the same /ws/audio stream as the recorder, but does its own FFT in
 * JavaScript: no AudioContext, so it works without a user gesture and
 * keeps running when the host speaker is muted or the volume is zero.
 * A soft limiter clamps the display and lights the LIMIT LED on peaks.
 */

(function () {
  "use strict";

  const FFT_SIZE = 2048;
  const BANDS = 32;
  const FPS = 15;
  const MIN_HZ = 50;
  const MAX_HZ = 16000;
  const DB_FLOOR = -78;
  const DB_TOP = -8;

  class Radix2 {
    constructor(n) {
      this.n = n;
      const bits = Math.round(Math.log2(n));
      this.rev = new Uint32Array(n);
      for (let i = 0; i < n; i++) {
        let r = 0;
        for (let b = 0; b < bits; b++) r = (r << 1) | ((i >> b) & 1);
        this.rev[i] = r;
      }
      this.cos = new Float32Array(n / 2);
      this.sin = new Float32Array(n / 2);
      for (let i = 0; i < n / 2; i++) {
        this.cos[i] = Math.cos((-2 * Math.PI * i) / n);
        this.sin[i] = Math.sin((-2 * Math.PI * i) / n);
      }
      this.re = new Float32Array(n);
      this.im = new Float32Array(n);
      this.window = new Float32Array(n);
      for (let i = 0; i < n; i++) {
        this.window[i] = 0.5 - 0.5 * Math.cos((2 * Math.PI * i) / (n - 1));
      }
    }

    run(samples) {
      const { n, rev, re, im, cos, sin, window } = this;
      for (let i = 0; i < n; i++) {
        const j = rev[i];
        re[i] = samples[j] * window[i];
        im[i] = 0;
      }
      for (let size = 2; size <= n; size <<= 1) {
        const half = size >> 1;
        const step = n / size;
        for (let i = 0; i < n; i += size) {
          for (let j = 0; j < half; j++) {
            const k = j * step;
            const a = i + j;
            const b = a + half;
            const tr = re[b] * cos[k] - im[b] * sin[k];
            const ti = re[b] * sin[k] + im[b] * cos[k];
            re[b] = re[a] - tr;
            im[b] = im[a] - ti;
            re[a] += tr;
            im[a] += ti;
          }
        }
      }
    }
  }

  class Spectrum {
    constructor(canvas) {
      this.canvas = canvas;
      this.ctx = canvas.getContext("2d");
      this.fft = null;
      this.rate = 48000;
      this.ring = new Float32Array(FFT_SIZE * 4);
      this.write = 0;
      this.count = 0;
      this.ws = null;
      this.meta = null;
      this.lastAudio = 0;
      this.disp = new Float32Array(BANDS);
      this.peaks = new Float32Array(BANDS);
      this.limiterUntil = 0;
      this.bands = null;
      this.timer = 0;
      this.retry = 0;
      this.wsOpen = false;
      this.mode = "spectrum";
      this.histMin = null;
      this.histMax = null;
      this.histPos = 0;
      this.histLen = 0;
      this.levelEl = document.querySelector("#spec-level");
      this.limitEl = document.querySelector("#spec-limit");
      this.titleEl = document.querySelector("#spec-title");
      this.hintEl = document.querySelector("#spec-hint");
      if (this.canvas) {
        this.canvas.addEventListener("click", () => this._toggleMode());
      }
      this._connect();
      this.timer = window.setInterval(() => this._frame(), 1000 / FPS);
    }

    _toggleMode() {
      this.mode = this.mode === "spectrum" ? "history" : "spectrum";
      if (this.mode === "history") {
        this.histPos = 0;
        this.histLen = 0;
      }
      if (this.titleEl) {
        this.titleEl.textContent = this.mode === "spectrum"
          ? "SPECTRUM · FIRMWARE PCM"
          : "HISTORY · FIRMWARE PCM";
      }
      if (this.hintEl) {
        this.hintEl.textContent = this.mode === "spectrum"
          ? "CLICK: HISTORY"
          : "CLICK: SPECTRUM";
      }
      this._frame();
    }

    _initHist() {
      const w = this.canvas.width;
      if (this.histMin && this.histMin.length === w) return;
      this.histMin = new Float32Array(w);
      this.histMax = new Float32Array(w);
      this.histPos = 0;
      this.histLen = 0;
    }

    _pushHist(mn, mx) {
      this._initHist();
      this.histMin[this.histPos] = mn;
      this.histMax[this.histPos] = mx;
      this.histPos = (this.histPos + 1) % this.histMin.length;
      if (this.histLen < this.histMin.length) this.histLen += 1;
    }

    _appendHistory(alive) {
      const n = Math.max(1, Math.round(this.rate / FPS));
      let mn = 0;
      let mx = 0;
      if (alive && this.count >= n) {
        const s = this._latest(n);
        for (let i = 0; i < s.length; i++) {
          const v = s[i];
          if (v < mn) mn = v;
          if (v > mx) mx = v;
        }
      }
      this._pushHist(mn, mx);
    }

    _levelDb(alive) {
      if (!alive) return -Infinity;
      const s = this._latest(FFT_SIZE);
      let sum = 0;
      for (let i = 0; i < FFT_SIZE; i++) sum += s[i] * s[i];
      const rms = Math.sqrt(sum / FFT_SIZE);
      return rms > 1e-6 ? 20 * Math.log10(rms) : -Infinity;
    }

    _wsUrl() {
      const proto = window.location.protocol === "https:" ? "wss" : "ws";
      return `${proto}://${window.location.host}/ws/audio`;
    }

    _connect() {
      let ws;
      try {
        ws = new WebSocket(this._wsUrl());
      } catch (_) {
        this._scheduleRetry();
        return;
      }
      ws.binaryType = "arraybuffer";
      ws.addEventListener("open", () => {
        this.ws = ws;
        this.wsOpen = true;
        this.retry = 0;
      });
      ws.addEventListener("message", (event) => {
        if (typeof event.data === "string") {
          try {
            this.meta = JSON.parse(event.data);
            if (this.meta && this.meta.rate) this.rate = Number(this.meta.rate);
            if (this.meta && this.meta.channels) this.channels = Number(this.meta.channels);
            this._buildBands();
          } catch (_) {
            /* ignore malformed metadata */
          }
          return;
        }
        if (event.data instanceof ArrayBuffer) this._push(event.data);
      });
      ws.addEventListener("close", () => {
        if (this.ws === ws) this.ws = null;
        this.wsOpen = false;
        this._scheduleRetry();
      });
      ws.addEventListener("error", () => {
        this.wsOpen = false;
        try {
          ws.close();
        } catch (_) {
          /* ignore */
        }
      });
    }

    _scheduleRetry() {
      if (this.retry) return;
      this.retry = window.setTimeout(() => {
        this.retry = 0;
        this._connect();
      }, 2000);
    }

    _buildBands() {
      if (this.bands) return;
      const nyquist = this.rate / 2;
      const top = Math.min(MAX_HZ, nyquist);
      const binHz = this.rate / FFT_SIZE;
      this.bands = [];
      for (let b = 0; b < BANDS; b++) {
        const f0 = MIN_HZ * Math.pow(top / MIN_HZ, b / BANDS);
        const f1 = MIN_HZ * Math.pow(top / MIN_HZ, (b + 1) / BANDS);
        let lo = Math.max(1, Math.floor(f0 / binHz));
        let hi = Math.max(lo + 1, Math.ceil(f1 / binHz));
        hi = Math.min(hi, FFT_SIZE / 2 - 1);
        this.bands.push([lo, hi]);
      }
      this.fft = new Radix2(FFT_SIZE);
    }

    _push(buffer) {
      const pcm = new Int16Array(buffer);
      const channels = this.channels || 2;
      const frames = Math.floor(pcm.length / channels);
      if (!this.fft) this._buildBands();
      for (let i = 0; i < frames; i++) {
        const base = i * channels;
        let v = pcm[base];
        if (channels > 1) v = (v + pcm[base + 1]) * 0.5;
        this.ring[this.write] = v / 32768;
        this.write = (this.write + 1) % this.ring.length;
        if (this.count < this.ring.length) this.count += 1;
      }
      this.lastAudio = performance.now();
    }

    _latest(n) {
      const out = new Float32Array(n);
      let idx = this.write - n;
      for (let i = 0; i < n; i++) {
        if (idx < 0) idx += this.ring.length;
        out[i] = this.ring[idx % this.ring.length];
        idx += 1;
      }
      return out;
    }

    _frame() {
      const now = performance.now();
      const alive = this.count >= FFT_SIZE && now - this.lastAudio < 1500;
      this._appendHistory(alive);
      if (this.mode === "history") {
        const db = this._levelDb(alive);
        if (this.levelEl) {
          this.levelEl.textContent = !this.wsOpen ? "NO LINK"
            : (Number.isFinite(db) ? `${db.toFixed(1)} dB` : "−∞ dB");
        }
        if (this.limitEl) this.limitEl.classList.remove("on");
        this._drawHistory();
        return;
      }
      if (!this.wsOpen) {
        if (this.levelEl) this.levelEl.textContent = "NO LINK";
      }
      if (!alive || !this.fft) {
        for (let i = 0; i < BANDS; i++) {
          this.disp[i] *= 0.86;
          this.peaks[i] = Math.max(this.disp[i], this.peaks[i] * 0.9);
        }
        this._draw(false);
        if (this.levelEl) this.levelEl.textContent = this.wsOpen ? "−∞ dB" : "NO LINK";
        return;
      }

      const samples = this._latest(FFT_SIZE);
      let sum = 0;
      for (let i = 0; i < FFT_SIZE; i++) sum += samples[i] * samples[i];
      const rms = Math.sqrt(sum / FFT_SIZE);
      const db = rms > 1e-6 ? 20 * Math.log10(rms) : -Infinity;
      if (this.levelEl) {
        this.levelEl.textContent = Number.isFinite(db) ? `${db.toFixed(1)} dB` : "−∞ dB";
      }

      this.fft.run(samples);
      const { re, im } = this.fft;
      const norm = 1 / (FFT_SIZE * 0.5);
      let clipped = false;
      for (let b = 0; b < BANDS; b++) {
        const [lo, hi] = this.bands[b];
        let peak = 0;
        for (let k = lo; k < hi; k++) {
          const mag = Math.sqrt(re[k] * re[k] + im[k] * im[k]) * norm;
          if (mag > peak) peak = mag;
        }
        const mdb = 20 * Math.log10(peak + 1e-9);
        let v = (mdb - DB_FLOOR) / (DB_TOP - DB_FLOOR);
        v = Math.max(0, Math.min(1, v));
        /* Soft limiter: compress the top 15 % instead of hard clipping. */
        if (v > 0.85) v = 0.85 + 0.15 * Math.tanh((v - 0.85) / 0.15);
        if (v >= 0.999) clipped = true;
        this.disp[b] = Math.max(v, this.disp[b] * 0.82);
        this.peaks[b] = Math.max(this.disp[b], this.peaks[b] * 0.94);
      }
      if (clipped) this.limiterUntil = now + 120;
      if (this.limitEl) {
        this.limitEl.classList.toggle("on", now < this.limiterUntil);
      }
      this._draw(true);
    }

    _drawHistory() {
      const ctx = this.ctx;
      const w = this.canvas.width;
      const h = this.canvas.height;
      ctx.clearRect(0, 0, w, h);
      ctx.fillStyle = "rgba(4, 16, 22, 0.9)";
      ctx.fillRect(0, 0, w, h);

      ctx.strokeStyle = "rgba(80, 200, 220, 0.10)";
      ctx.lineWidth = 1;
      for (let i = 1; i < 4; i++) {
        const y = Math.round((h * i) / 4) + 0.5;
        ctx.beginPath();
        ctx.moveTo(0, y);
        ctx.lineTo(w, y);
        ctx.stroke();
      }
      const mid = h / 2;
      ctx.strokeStyle = "rgba(80, 200, 220, 0.22)";
      ctx.beginPath();
      ctx.moveTo(0, mid + 0.5);
      ctx.lineTo(w, mid + 0.5);
      ctx.stroke();

      if (this.histMin) {
        const ampScale = h / 2 - 2;
        const len = this.histMin.length;
        for (let i = 0; i < this.histLen; i++) {
          const age = this.histLen - 1 - i; /* 0 = newest */
          const idx = (this.histPos - 1 - age + len) % len;
          const x = w - 1 - age;
          const mn = this.histMin[idx];
          const mx = this.histMax[idx];
          /* Quiet tracks (e.g. -20 dBFS) are only a few pixels high.
             Soft-compress with tanh so fades stay visible without
             hard-clipping loud passages. */
          const GAIN = 4.0;
          const smx = Math.tanh(mx * GAIN);
          const smn = Math.tanh(mn * GAIN);
          const y1 = mid - smx * ampScale;
          const y2 = mid - smn * ampScale;
          const amp = Math.max(Math.abs(smx), Math.abs(smn));
          if (amp < 0.0015) {
            ctx.strokeStyle = "rgba(50, 110, 120, 0.35)";
          } else {
            const g = Math.min(1, amp * 3.2);
            ctx.strokeStyle =
              `rgba(${60 + Math.round(120 * g)}, ${190 + Math.round(50 * g)}, 215, ${0.55 + 0.4 * g})`;
          }
          ctx.beginPath();
          ctx.moveTo(x + 0.5, y1);
          ctx.lineTo(x + 0.5, Math.max(y2, y1 + 1));
          ctx.stroke();
        }
      }

      ctx.fillStyle = "rgba(120, 200, 210, 0.45)";
      ctx.font = "9px monospace";
      const span = Math.round(w / FPS);
      ctx.fillText(`RIGHT = NOW · ${span} s`, 6, 12);
      if (!this.wsOpen) {
        ctx.fillStyle = "rgba(255, 150, 120, 0.65)";
        ctx.fillText("NO AUDIO LINK", 6, 24);
      }
    }

    _draw(active) {
      const ctx = this.ctx;
      const w = this.canvas.width;
      const h = this.canvas.height;
      ctx.clearRect(0, 0, w, h);

      ctx.fillStyle = "rgba(4, 16, 22, 0.9)";
      ctx.fillRect(0, 0, w, h);

      ctx.strokeStyle = "rgba(80, 200, 220, 0.10)";
      ctx.lineWidth = 1;
      for (let i = 1; i < 4; i++) {
        const y = Math.round((h * i) / 4) + 0.5;
        ctx.beginPath();
        ctx.moveTo(0, y);
        ctx.lineTo(w, y);
        ctx.stroke();
      }

      const gap = 1;
      const bw = (w - gap * (BANDS - 1)) / BANDS;
      for (let b = 0; b < BANDS; b++) {
        const x = b * (bw + gap);
        const value = this.disp[b];
        const bh = Math.max(1, Math.round(value * (h - 2)));
        const grad = ctx.createLinearGradient(0, h, 0, h - bh);
        grad.addColorStop(0, "rgba(40, 200, 210, 0.85)");
        grad.addColorStop(0.72, "rgba(120, 230, 200, 0.92)");
        grad.addColorStop(1, "rgba(255, 176, 96, 0.95)");
        ctx.fillStyle = grad;
        ctx.fillRect(x, h - bh, Math.max(1, bw), bh);

        const peakY = h - Math.max(1, Math.round(this.peaks[b] * (h - 2)));
        ctx.fillStyle = "rgba(220, 255, 250, 0.8)";
        ctx.fillRect(x, peakY, Math.max(1, bw), 1);
      }

      if (!active) {
        ctx.fillStyle = "rgba(120, 200, 210, 0.45)";
        ctx.font = "9px monospace";
        ctx.fillText(this.wsOpen ? "NO PCM" : "NO AUDIO LINK", 6, 12);
      }
    }
  }

  window.SlSpectrum = {
    create: (canvas) => {
      if (!canvas) return null;
      const instance = new Spectrum(canvas);
      /* Debug/test hook: lets the console feed synthetic PCM. */
      window.__slSpectrum = instance;
      return instance;
    },
  };
})();
