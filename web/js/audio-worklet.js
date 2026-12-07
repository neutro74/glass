// Plays decoded audio from a small ring buffer, trimming it when it grows so delay never piles up.
const TARGET = 1440; // 30 ms at 48 kHz
const MAX = TARGET + 2880;

class GlassPlayer extends AudioWorkletProcessor {
  constructor() {
    super();
    this.size = 48000;
    this.buf = [new Float32Array(this.size), new Float32Array(this.size)];
    this.read = 0;
    this.write = 0;
    this.filled = 0;
    this.primed = false;
    this.port.onmessage = (e) => this.push(e.data);
  }

  push(channels) {
    const n = channels[0].length;
    for (let i = 0; i < n; i++) {
      this.buf[0][this.write] = channels[0][i];
      this.buf[1][this.write] = channels[1] ? channels[1][i] : channels[0][i];
      this.write = (this.write + 1) % this.size;
    }
    this.filled = Math.min(this.size, this.filled + n);
    if (this.filled > MAX) {
      const skip = this.filled - TARGET;
      this.read = (this.read + skip) % this.size;
      this.filled -= skip;
    }
    if (this.filled >= TARGET) this.primed = true;
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    const n = out[0].length;
    if (!this.primed || this.filled < n) {
      this.primed = false;
      return true;
    }
    for (let i = 0; i < n; i++) {
      out[0][i] = this.buf[0][this.read];
      if (out[1]) out[1][i] = this.buf[1][this.read];
      this.read = (this.read + 1) % this.size;
    }
    this.filled -= n;
    return true;
  }
}

registerProcessor('glass-player', GlassPlayer);
