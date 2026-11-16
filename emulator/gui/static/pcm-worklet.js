/* SL6801 firmware audio -> Web Audio bridge.
 *
 * Receives raw S16LE interleaved PCM from the GUI backend (WebSocket) and
 * turns it into a stereo stream that can be mixed into a MediaRecorder
 * without touching the speakers.
 */

class Sl6801PcmSink extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const opts = (options && options.processorOptions) || {};
    this.channels = opts.channels === 1 ? 1 : 2;
    this.capacity = Math.max(4096, Math.floor(sampleRate * 1.0));
    this.left = new Float32Array(this.capacity);
    this.right = new Float32Array(this.capacity);
    this.head = 0;
    this.count = 0;
    this.underruns = 0;
    this.dropped = 0;
    this.bytes = 0;
    this.lastReport = 0;
    this.latencyCap = Math.floor(sampleRate * 0.25);

    this.port.onmessage = (event) => {
      if (event.data instanceof ArrayBuffer) this.push(event.data);
    };
  }

  push(buffer) {
    const pcm = new Int16Array(buffer);
    const frames = Math.floor(pcm.length / this.channels);
    for (let i = 0; i < frames; i++) {
      const at = (this.head + this.count) % this.capacity;
      const l = pcm[i * this.channels] / 32768;
      this.left[at] = l;
      this.right[at] = this.channels > 1 ? pcm[i * this.channels + 1] / 32768 : l;
      this.count += 1;
      if (this.count >= this.capacity) {
        this.head = (this.head + 1) % this.capacity;
        this.count = this.capacity - 1;
        this.dropped += 1;
      }
    }
    this.bytes += buffer.byteLength;
    if (this.count > this.latencyCap) {
      const over = this.count - this.latencyCap;
      this.head = (this.head + over) % this.capacity;
      this.count -= over;
      this.dropped += over;
    }
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || !out.length) return true;
    const left = out[0];
    const right = out[1] || out[0];
    const n = left.length;

    if (this.count >= n) {
      for (let i = 0; i < n; i++) {
        left[i] = this.left[this.head];
        right[i] = this.right[this.head];
        this.head = (this.head + 1) % this.capacity;
      }
      this.count -= n;
    } else {
      for (let i = 0; i < n; i++) {
        left[i] = 0;
        right[i] = 0;
      }
      if (this.count > 0) {
        this.head = (this.head + this.count) % this.capacity;
        this.count = 0;
      }
      this.underruns += 1;
    }

    this.lastReport += n;
    if (this.lastReport >= sampleRate / 4) {
      this.lastReport = 0;
      this.port.postMessage({
        type: "stats",
        buffered: this.count / sampleRate,
        underruns: this.underruns,
        dropped: this.dropped,
        bytes: this.bytes,
      });
    }
    return true;
  }
}

registerProcessor("sl6801-pcm", Sl6801PcmSink);
