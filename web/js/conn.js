import { WsMedia } from './wsmedia.js';

// Accepts "host/path", "wss://host/path" or "localhost:8723".
export function socketUrl(address) {
  let a = address.trim();
  if (/^wss?:\/\//i.test(a)) return a;
  a = a.replace(/^https?:\/\//i, '');
  const local = /^(localhost|127\.|\[::1\]|192\.168\.|10\.|172\.(1[6-9]|2\d|3[01])\.)/.test(a);
  return (local ? 'ws://' : 'wss://') + a;
}

export class Connection extends EventTarget {
  constructor({ address, key, video, audio, canvas }) {
    super();
    this.url = socketUrl(address);
    this.key = key;
    this.video = video;
    this.audio = audio;
    this.canvas = canvas;
    this.ws = null;
    this.pc = null;
    this.dcInput = null;
    this.dcMove = null;
    this.media = null;
    this.transport = null;
    this.hello = null;
    this.stream = null;
    this.clock = { offset: 0, rtt: Infinity, samples: [] };
    this.latency = { total: null, network: null, decode: null };
    this.client = { fps: 0, decodeMs: null, lost: 0, jitterMs: null, framesDropped: 0, codec: '' };
    this.closed = false;
    this._frames = 0;
    this._lastStatsAt = performance.now();
  }

  emit(type, detail) {
    this.dispatchEvent(new CustomEvent(type, { detail }));
  }

  open() {
    return new Promise((resolve, reject) => {
      let ws;
      try {
        ws = new WebSocket(this.url);
      } catch (e) {
        reject(new Error('That address is not valid'));
        return;
      }
      ws.binaryType = 'arraybuffer';
      this.ws = ws;
      const timer = setTimeout(() => {
        ws.close();
        reject(new Error('The PC did not answer'));
      }, 8000);
      ws.onopen = () => ws.send(JSON.stringify({ t: 'auth', key: this.key }));
      ws.onerror = () => {
        clearTimeout(timer);
        reject(new Error('Could not reach the PC'));
      };
      ws.onclose = () => {
        clearTimeout(timer);
        if (!this.hello) reject(new Error('The PC closed the connection'));
        else if (!this.closed) {
          this.closed = true;
          this.teardown();
          this.emit('closed', { reason: this.byeReason || 'Connection lost' });
        }
      };
      ws.onmessage = (ev) => {
        if (typeof ev.data !== 'string') {
          this.media?.packet(ev.data);
          return;
        }
        const msg = JSON.parse(ev.data);
        if (msg.t === 'hello') {
          clearTimeout(timer);
          this.hello = msg;
          this.syncClock();
          this._pingTimer = setInterval(() => this.syncClock(), 2000);
          resolve(msg);
        } else if (msg.t === 'error') {
          clearTimeout(timer);
          reject(new Error(msg.code === 'auth' ? 'Wrong key' : msg.message));
        } else {
          this.onMessage(msg);
        }
      };
    });
  }

  send(obj) {
    if (this.ws?.readyState === WebSocket.OPEN) this.ws.send(JSON.stringify(obj));
  }

  syncClock() {
    this.send({ t: 'ping', c: performance.timeOrigin + performance.now() });
  }

  // Server clock in ms for a local performance.now() value.
  serverMs(perfNow) {
    return performance.timeOrigin + perfNow + this.clock.offset;
  }

  async start(transport, settings) {
    this.settings = settings;
    this.wanted = transport;
    if (transport === 'ws') return this.startWs();
    await this.startRtc();
    if (transport === 'auto') {
      // UDP is often blocked on school and work networks: fall back to the WebSocket.
      this._fallback = setTimeout(() => {
        if (this.pc?.connectionState !== 'connected') {
          this.emit('notice', 'Direct connection blocked, using the HTTPS stream');
          this.stopRtc();
          this.startWs();
        }
      }, 5000);
    }
  }

  startWs() {
    this.transport = 'ws';
    this.media = new WsMedia({
      canvas: this.canvas,
      onFrame: (captureUs, decodedAt, receivedAt) => this.frameShown(captureUs, decodedAt, receivedAt),
      onNeedKey: () => this.send({ t: 'key' }),
      volume: this.volume ?? 1,
      muted: this.muted ?? false,
    });
    this.send({ t: 'start', transport: 'ws', settings: this.settings });
    this.emit('transport', 'ws');
  }

  async startRtc() {
    this.transport = 'webrtc';
    const pc = new RTCPeerConnection({
      iceServers: [{ urls: ['stun:stun.l.google.com:19302', 'stun:stun.cloudflare.com:3478'] }],
      bundlePolicy: 'max-bundle',
    });
    this.pc = pc;
    pc.onicecandidate = (e) => {
      if (e.candidate) this.send({ t: 'cand', cand: e.candidate.candidate, mid: e.candidate.sdpMid });
    };
    pc.ontrack = (e) => {
      // Show frames the moment they decode; audio gets the smallest buffer the browser allows.
      if ('jitterBufferTarget' in e.receiver) e.receiver.jitterBufferTarget = e.track.kind === 'video' ? 0 : this.audioBufferMs ?? 0;
      if ('playoutDelayHint' in e.receiver) e.receiver.playoutDelayHint = 0;
      const stream = new MediaStream([e.track]);
      if (e.track.kind === 'video') {
        this.video.srcObject = stream;
        this.video.play().catch(() => {});
        this.watchFrames();
      } else {
        this.audio.srcObject = stream;
        this.audio.play().catch(() => this.emit('notice', 'Click the stream to turn on sound'));
      }
    };
    pc.onconnectionstatechange = () => {
      this.emit('rtcstate', pc.connectionState);
      if (pc.connectionState === 'connected') clearTimeout(this._fallback);
      if (pc.connectionState === 'failed' && this.wanted === 'auto' && this.transport === 'webrtc') {
        clearTimeout(this._fallback);
        this.emit('notice', 'Direct connection failed, using the HTTPS stream');
        this.stopRtc();
        this.startWs();
      }
    };
    pc.ondatachannel = (e) => {
      if (e.channel.label === 'input') this.dcInput = e.channel;
      if (e.channel.label === 'move') this.dcMove = e.channel;
    };
    this.send({ t: 'start', transport: 'webrtc', settings: this.settings });
    this.emit('transport', 'webrtc');
  }

  async onMessage(msg) {
    switch (msg.t) {
      case 'offer': {
        if (!this.pc) return;
        await this.pc.setRemoteDescription({ type: 'offer', sdp: msg.sdp });
        const answer = await this.pc.createAnswer();
        await this.pc.setLocalDescription(answer);
        this.send({ t: 'answer', sdp: this.pc.localDescription.sdp });
        break;
      }
      case 'cand':
        if (this.pc && msg.cand) this.pc.addIceCandidate({ candidate: msg.cand, sdpMid: msg.mid }).catch(() => {});
        break;
      case 'stream':
        this.stream = msg;
        break;
      case 'pong': {
        const now = performance.timeOrigin + performance.now();
        const rtt = now - msg.c;
        const offset = msg.s / 1000 - (msg.c + rtt / 2);
        // Keep the offset from the quickest recent round trips; slow ones are skewed.
        this.clock.samples.push({ rtt, offset });
        if (this.clock.samples.length > 10) this.clock.samples.shift();
        const best = this.clock.samples.reduce((a, b) => (b.rtt < a.rtt ? b : a));
        this.clock.offset = best.offset;
        this.clock.rtt = rtt;
        break;
      }
      case 'stats':
        this.collectClientStats().then(() => this.emit('stats', { server: msg, client: this.client, latency: this.latency, clock: this.clock }));
        if (msg.live) this.emit('live', msg.live);
        break;
      case 'live':
        this.emit('live', msg.live);
        break;
      case 'clip':
        this.emit('clip', msg.text);
        break;
      case 'bye':
        this.byeReason = msg.reason;
        break;
    }
  }

  watchFrames() {
    const v = this.video;
    if (!v.requestVideoFrameCallback) return;
    const step = (now, meta) => {
      if (this.transport !== 'webrtc' || this.closed) return;
      if (this.stream?.rtpStart !== undefined && meta.rtpTimestamp !== undefined) {
        const ticks = (meta.rtpTimestamp - this.stream.rtpStart) >>> 0;
        const captureUs = this.stream.baseUs + (ticks * 1000) / 90;
        const shown = meta.expectedDisplayTime ?? now;
        this.frameShown(captureUs, meta.presentationTime ?? now, meta.receiveTime ?? null, shown);
      } else {
        this._frames++;
      }
      v.requestVideoFrameCallback(step);
    };
    v.requestVideoFrameCallback(step);
  }

  // All times are performance.now() values except captureUs (server clock, microseconds).
  frameShown(captureUs, decodedAt, receivedAt, shownAt = decodedAt) {
    this._frames++;
    const total = this.serverMs(shownAt) - captureUs / 1000;
    const smooth = (old, v) => (old == null ? v : old * 0.9 + v * 0.1);
    if (total > -50 && total < 5000) this.latency.total = smooth(this.latency.total, Math.max(0, total));
    if (receivedAt != null) {
      const net = this.serverMs(receivedAt) - captureUs / 1000;
      if (net > -50 && net < 5000) this.latency.network = smooth(this.latency.network, Math.max(0, net));
      this.latency.decode = smooth(this.latency.decode, Math.max(0, shownAt - receivedAt));
    }
  }

  async collectClientStats() {
    const now = performance.now();
    const secs = (now - this._lastStatsAt) / 1000;
    this._lastStatsAt = now;
    this.client.fps = this._frames / secs;
    this._frames = 0;
    if (this.transport === 'ws' && this.media) {
      Object.assign(this.client, this.media.stats());
      return;
    }
    if (!this.pc) return;
    const report = await this.pc.getStats();
    report.forEach((s) => {
      if (s.type === 'inbound-rtp' && s.kind === 'video') {
        const prev = this._prevVideo;
        this.client.lost = s.packetsLost ?? 0;
        this.client.framesDropped = s.framesDropped ?? 0;
        this.client.jitterMs = s.jitterBufferDelay && s.jitterBufferEmittedCount ? (s.jitterBufferDelay / s.jitterBufferEmittedCount) * 1000 : null;
        if (prev && s.framesDecoded > prev.framesDecoded) {
          this.client.decodeMs = ((s.totalDecodeTime - prev.totalDecodeTime) / (s.framesDecoded - prev.framesDecoded)) * 1000;
          this.client.lossPct = s.packetsReceived > prev.packetsReceived
            ? (100 * (s.packetsLost - prev.packetsLost)) / Math.max(1, s.packetsReceived - prev.packetsReceived + s.packetsLost - prev.packetsLost)
            : 0;
        }
        this.client.decoder = s.decoderImplementation || '';
        this.client.powerEfficient = s.powerEfficientDecoder;
        this.client.size = s.frameWidth ? `${s.frameWidth}×${s.frameHeight}` : '';
        this._prevVideo = s;
        const codec = report.get(s.codecId);
        if (codec) this.client.codec = `${codec.mimeType.split('/')[1]} ${/profile-level-id=(\w+)/.exec(codec.sdpFmtpLine || '')?.[1] || ''}`.trim();
      }
    });
  }

  input(event, lossy = false) {
    const text = JSON.stringify(event);
    const dc = lossy ? this.dcMove : this.dcInput;
    if (dc?.readyState === 'open') dc.send(text);
    else this.send({ t: 'input', e: event });
  }

  setSettings(settings) {
    this.settings = { ...this.settings, ...settings };
    this.send({ t: 'settings', settings });
  }

  setVolume(volume, muted) {
    this.volume = volume;
    this.muted = muted;
    this.audio.volume = volume;
    this.audio.muted = muted;
    this.media?.setVolume(volume, muted);
  }

  stopRtc() {
    this.pc?.close();
    this.pc = null;
    this.dcInput = this.dcMove = null;
    this.video.srcObject = null;
    this.audio.srcObject = null;
  }

  teardown() {
    clearTimeout(this._fallback);
    clearInterval(this._pingTimer);
    this.stopRtc();
    this.media?.close();
    this.media = null;
  }

  close() {
    if (this.closed) return;
    this.closed = true;
    this.input(['ka']);
    this.teardown();
    this.ws?.close();
  }
}
