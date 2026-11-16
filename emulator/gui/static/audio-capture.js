/* Firmware audio capture for the SL6801 GUI.
 *
 * Connects to the backend PCM WebSocket, feeds a Web Audio worklet and
 * exposes the resulting MediaStreamTrack so the screen recorder can mux
 * the console audio into the exported webm.  Playback to the speakers is
 * handled by the backend (miniaudio) and is independent from this path.
 */

(function () {
  "use strict";

  const WORKLET_URL = "/static/pcm-worklet.js";
  const TARGET_RATE = 48000;

  function wsUrl() {
    const proto = window.location.protocol === "https:" ? "wss" : "ws";
    return `${proto}://${window.location.host}/ws/audio`;
  }

  class FirmwareAudio {
    constructor() {
      this.ctx = null;
      this.node = null;
      this.dest = null;
      this.ws = null;
      this.track = null;
      this.meta = null;
      this.error = null;
      this.stats = { buffered: 0, underruns: 0, dropped: 0, bytes: 0 };
      this._listeners = new Set();
    }

    get active() {
      return Boolean(this.track);
    }

    onState(fn) {
      this._listeners.add(fn);
      return () => this._listeners.delete(fn);
    }

    _emit() {
      const st = this.status();
      for (const fn of this._listeners) {
        try {
          fn(st);
        } catch (_) {
          /* a listener must never break the audio path */
        }
      }
    }

    status() {
      return {
        active: Boolean(this.track),
        ready: Boolean(this.node),
        meta: this.meta,
        error: this.error,
        ...this.stats,
      };
    }

    async start() {
      if (this.track) return this.track;
      const Ctx = window.AudioContext || window.webkitAudioContext;
      if (!Ctx || !window.AudioWorkletNode) {
        this.error = "Web Audio worklet is unavailable";
        this._emit();
        return null;
      }
      try {
        this.ctx = new Ctx({ sampleRate: TARGET_RATE, latencyHint: "interactive" });
        if (this.ctx.state === "suspended") await this.ctx.resume();
        await this.ctx.audioWorklet.addModule(WORKLET_URL);
        this.node = new AudioWorkletNode(this.ctx, "sl6801-pcm", {
          numberOfInputs: 0,
          numberOfOutputs: 1,
          outputChannelCount: [2],
          processorOptions: { channels: 2 },
        });
        this.dest = this.ctx.createMediaStreamDestination();
        this.dest.channelCount = 2;
        this.node.connect(this.dest);
        this.node.port.onmessage = (event) => {
          if (event.data && event.data.type === "stats") {
            this.stats = event.data;
            this._emit();
          }
        };
      } catch (err) {
        this.error = `audio init: ${err.message || err}`;
        await this.stop();
        return null;
      }

      const ok = await this._connect();
      if (!ok) {
        await this.stop();
        return null;
      }
      await this._prebuffer(400);
      this.track = this.dest.stream.getAudioTracks()[0] || null;
      if (!this.track) this.error = "no audio track produced";
      this._emit();
      return this.track;
    }

    _connect() {
      return new Promise((resolve) => {
        let ws;
        try {
          ws = new WebSocket(wsUrl());
        } catch (err) {
          this.error = `audio socket: ${err.message || err}`;
          resolve(false);
          return;
        }
        ws.binaryType = "arraybuffer";
        const timer = window.setTimeout(() => {
          this.error = "audio socket timeout";
          try {
            ws.close();
          } catch (_) {
            /* ignore */
          }
          resolve(false);
        }, 2500);
        ws.addEventListener("open", () => {
          window.clearTimeout(timer);
          this.ws = ws;
          this.error = null;
          resolve(true);
        });
        ws.addEventListener("message", (event) => {
          if (typeof event.data === "string") {
            try {
              this.meta = JSON.parse(event.data);
            } catch (_) {
              /* ignore malformed metadata */
            }
            this._emit();
            return;
          }
          if (event.data instanceof ArrayBuffer && this.node) {
            this.node.port.postMessage(event.data, [event.data]);
          }
        });
        ws.addEventListener("error", () => {
          window.clearTimeout(timer);
          this.error = "audio socket error";
          resolve(false);
        });
        ws.addEventListener("close", () => {
          window.clearTimeout(timer);
          if (this.ws === ws) this.ws = null;
          this._emit();
        });
      });
    }

    _prebuffer(ms) {
      return new Promise((resolve) => {
        const started = performance.now();
        const tick = () => {
          const buffered = this.stats.buffered || 0;
          if (buffered >= 0.12 || performance.now() - started >= ms) resolve();
          else window.setTimeout(tick, 40);
        };
        tick();
      });
    }

    async stop() {
      const ws = this.ws;
      this.ws = null;
      if (ws) {
        try {
          ws.close();
        } catch (_) {
          /* ignore */
        }
      }
      if (this.track) {
        try {
          this.track.stop();
        } catch (_) {
          /* ignore */
        }
      }
      this.track = null;
      if (this.node) {
        try {
          this.node.port.onmessage = null;
          this.node.disconnect();
        } catch (_) {
          /* ignore */
        }
      }
      this.node = null;
      this.dest = null;
      const ctx = this.ctx;
      this.ctx = null;
      if (ctx) {
        try {
          await ctx.close();
        } catch (_) {
          /* ignore */
        }
      }
      this.stats = { buffered: 0, underruns: 0, dropped: 0, bytes: 0 };
      this._emit();
    }
  }

  window.SlAudio = {
    create: () => new FirmwareAudio(),
    supported: Boolean(
      (window.AudioContext || window.webkitAudioContext) &&
        window.AudioWorkletNode &&
        typeof window.MediaRecorder === "function"
    ),
  };
})();
