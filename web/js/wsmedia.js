// Decodes the WebSocket stream with WebCodecs. Packet: [type u8][key u8][captureUs i64 LE][payload].
const hex = (n) => n.toString(16).padStart(2, '0');

function codecFromKeyframe(data) {
  for (let i = 0; i + 4 < data.length; i++) {
    if (data[i] === 0 && data[i + 1] === 0 && data[i + 2] === 1 && (data[i + 3] & 0x1f) === 7) {
      return `avc1.${hex(data[i + 4])}${hex(data[i + 5])}${hex(data[i + 6])}`;
    }
  }
  return null;
}

export class WsMedia {
  constructor({ canvas, onFrame, onNeedKey, volume, muted }) {
    this.canvas = canvas;
    this.ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
    this.onFrame = onFrame;
    this.onNeedKey = onNeedKey;
    this.decoder = null;
    this.codec = null;
    this.waitKey = true;
    this.received = new Map();
    this.decodeTimes = [];
    this.dropped = 0;
    this.volume = volume;
    this.muted = muted;
    this.audioReady = this.setupAudio().catch(() => null);
  }

  async setupAudio() {
    this.actx = new AudioContext({ latencyHint: 'interactive', sampleRate: 48000 });
    await this.actx.audioWorklet.addModule(new URL('./audio-worklet.js', import.meta.url));
    this.node = new AudioWorkletNode(this.actx, 'glass-player', { outputChannelCount: [2] });
    this.gain = this.actx.createGain();
    this.node.connect(this.gain).connect(this.actx.destination);
    this.setVolume(this.volume, this.muted);
    this.adec = new AudioDecoder({
      output: (data) => {
        const ch = [];
        for (let c = 0; c < data.numberOfChannels; c++) {
          const buf = new Float32Array(data.numberOfFrames);
          data.copyTo(buf, { planeIndex: c, format: 'f32-planar' });
          ch.push(buf);
        }
        data.close();
        this.node.port.postMessage(ch, ch.map((b) => b.buffer));
      },
      error: () => {},
    });
    this.adec.configure({ codec: 'opus', sampleRate: 48000, numberOfChannels: 2 });
  }

  resume() {
    this.actx?.resume();
  }

  setVolume(volume, muted) {
    this.volume = volume;
    this.muted = muted;
    if (this.gain) this.gain.gain.value = muted ? 0 : volume;
  }

  packet(buf) {
    const view = new DataView(buf);
    const type = view.getUint8(0);
    const key = view.getUint8(1) === 1;
    const captureUs = Number(view.getBigInt64(2, true));
    const data = new Uint8Array(buf, 10);
    if (type === 1) this.video(data, key, captureUs);
    else if (type === 2 && this.adec?.state === 'configured') {
      this.adec.decode(new EncodedAudioChunk({ type: 'key', timestamp: captureUs, data }));
    }
  }

  video(data, key, captureUs) {
    const now = performance.now();
    if (key) {
      const codec = codecFromKeyframe(data);
      if (codec && (codec !== this.codec || !this.decoder || this.decoder.state === 'closed')) this.configure(codec);
      this.waitKey = false;
    }
    if (this.waitKey || !this.decoder || this.decoder.state !== 'configured') return;
    // More than a couple of frames queued means the decoder fell behind: skip to the next keyframe.
    if (this.decoder.decodeQueueSize > 3) {
      this.dropped++;
      this.waitKey = true;
      this.decoder.reset();
      this.decoder.configure(this.config);
      this.onNeedKey();
      return;
    }
    this.received.set(captureUs, now);
    this.decoder.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp: captureUs, data }));
  }

  configure(codec) {
    this.decoder?.close?.();
    this.codec = codec;
    this.config = { codec, optimizeForLatency: true, hardwareAcceleration: 'no-preference' };
    this.decoder = new VideoDecoder({
      output: (frame) => this.draw(frame),
      error: () => {
        this.waitKey = true;
        this.codec = null;
        this.onNeedKey();
      },
    });
    this.decoder.configure(this.config);
  }

  draw(frame) {
    const c = this.canvas;
    if (c.width !== frame.displayWidth || c.height !== frame.displayHeight) {
      c.width = frame.displayWidth;
      c.height = frame.displayHeight;
      c.dispatchEvent(new Event('resize'));
    }
    this.ctx.drawImage(frame, 0, 0);
    const ts = frame.timestamp;
    frame.close();
    const now = performance.now();
    const receivedAt = this.received.get(ts);
    this.received.delete(ts);
    if (this.received.size > 120) this.received.clear();
    if (receivedAt != null) {
      this.decodeTimes.push(now - receivedAt);
      if (this.decodeTimes.length > 60) this.decodeTimes.shift();
    }
    this.onFrame(ts, now, receivedAt ?? null);
  }

  stats() {
    const d = this.decodeTimes;
    return {
      decodeMs: d.length ? d.reduce((a, b) => a + b, 0) / d.length : null,
      framesDropped: this.dropped,
      codec: this.codec || '',
      decoder: 'WebCodecs',
      size: this.canvas.width ? `${this.canvas.width}×${this.canvas.height}` : '',
      lost: 0,
      lossPct: 0,
    };
  }

  close() {
    try {
      this.decoder?.close();
      this.adec?.close();
    } catch {}
    this.actx?.close();
  }
}
