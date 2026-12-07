import { Connection } from './conn.js';
import { InputCapture } from './input.js';

const $ = (s) => document.querySelector(s);
const store = {
  get(k, d) {
    try {
      const v = localStorage.getItem('glass.' + k);
      return v == null ? d : JSON.parse(v);
    } catch {
      return d;
    }
  },
  set(k, v) {
    localStorage.setItem('glass.' + k, JSON.stringify(v));
  },
  del(k) {
    localStorage.removeItem('glass.' + k);
  },
};

const DEFAULTS = {
  transport: 'auto', output: '', width: 0, fps: 60, bitrate: 20000, encoder: 'nvenc',
  cursorMode: 'local', fit: 'contain', smooth: true, hud: 'off',
  mouseMode: 'absolute', scrollSpeed: 1, invertScroll: false, keyboardLock: true, pasteSync: false,
  audio: true, volume: 1, muted: false, audioBitrate: 128, audioBufferMs: 0,
};
const settings = { ...DEFAULTS, ...store.get('settings', {}) };
const saveSettings = () => store.set('settings', settings);

const remoteSettings = () => ({
  output: settings.output, width: settings.width, fps: settings.fps, bitrate: settings.bitrate,
  encoder: settings.encoder, cursor: settings.cursorMode === 'pc', audio: settings.audio, audioBitrate: settings.audioBitrate,
});

const icon = (d) => `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.75" stroke-linecap="round" stroke-linejoin="round">${d}</svg>`;
const ICONS = {
  fullscreen: icon('<path d="M4 9V5a1 1 0 0 1 1-1h4M15 4h4a1 1 0 0 1 1 1v4M20 15v4a1 1 0 0 1-1 1h-4M9 20H5a1 1 0 0 1-1-1v-4"/>'),
  lock: icon('<rect x="6" y="3" width="12" height="18" rx="6"/><path d="M12 7v4"/>'),
  sound: icon('<path d="M4 9.5v5h3.5L12 19V5L7.5 9.5H4Z"/><path d="M15.5 9a4 4 0 0 1 0 6M18 6.5a7.5 7.5 0 0 1 0 11"/>'),
  muted: icon('<path d="M4 9.5v5h3.5L12 19V5L7.5 9.5H4Z"/><path d="m16 9.5 5 5M21 9.5l-5 5"/>'),
  paste: icon('<rect x="6" y="4" width="12" height="17" rx="2"/><path d="M9 4h6v3H9zM12 11v6M9.5 14.5 12 17l2.5-2.5"/>'),
  copy: icon('<rect x="6" y="4" width="12" height="17" rx="2"/><path d="M9 4h6v3H9zM12 17v-6M9.5 13.5 12 11l2.5 2.5"/>'),
  stats: icon('<path d="M5 20V10M12 20V4M19 20v-7"/>'),
  settings: icon('<path d="M4 7h10M18 7h2M4 17h4M12 17h8"/><circle cx="16" cy="7" r="2"/><circle cx="10" cy="17" r="2"/>'),
  power: icon('<path d="M12 3v8"/><path d="M6.5 7a7.5 7.5 0 1 0 11 0"/>'),
  close: icon('<path d="m6 6 12 12M18 6 6 18"/>'),
};

let conn = null;
let input = null;
let hello = null;
let lastStats = null;
let live = null;
let tab = 'stream';

// Views

function show(view) {
  for (const v of ['connect', 'stream']) $('#' + v).classList.toggle('hidden', v !== view);
}

function toast(text, ms = 2400) {
  const t = $('#toast');
  t.textContent = text;
  t.classList.add('show');
  clearTimeout(toast.timer);
  toast.timer = setTimeout(() => t.classList.remove('show'), ms);
}

function status(text, error = false) {
  const s = $('#connect-status');
  s.textContent = text;
  s.classList.toggle('error', error);
}

// Connecting

function loadForm() {
  const saved = store.get('conn', null);
  // A link like …#a=host/path&k=key fills the form and connects; the key never reaches a server.
  const params = new URLSearchParams(location.hash.slice(1));
  if (params.get('a')) {
    $('#address').value = params.get('a');
    $('#key').value = params.get('k') || '';
    history.replaceState(null, '', location.pathname + location.search);
    if (params.get('k')) setTimeout(() => $('#connect-form').requestSubmit(), 0);
    return;
  }
  if (saved) {
    $('#address').value = saved.address || '';
    $('#key').value = saved.key || '';
    $('#remember').checked = !!saved.key;
  }
}

async function connect(address, key) {
  $('#connect-btn').disabled = true;
  status('Connecting');
  const c = new Connection({ address, key, video: $('#video'), audio: $('#audio'), canvas: $('#canvas') });
  try {
    hello = await c.open();
  } catch (e) {
    status(e.message, true);
    $('#connect-btn').disabled = false;
    return;
  }
  conn = c;
  live = hello.live;
  if ($('#remember').checked) store.set('conn', { address, key });
  else store.set('conn', { address });
  status('');
  $('#connect-btn').disabled = false;
  reconcileSettings();
  startStream();
  show('stream');
  buildBar();
  renderPanel();
  showBar(true);
  setTimeout(() => showBar(false), 2500);
}

// Drops choices the PC cannot do (an encoder it lacks, a display that is gone).
function reconcileSettings() {
  if (!hello.encoders.includes(settings.encoder) && hello.encoders.length) settings.encoder = hello.encoders[0];
  if (settings.output && !hello.outputs.some((o) => o.name === settings.output)) settings.output = '';
  saveSettings();
}

function startStream() {
  conn.addEventListener('stats', (e) => onStats(e.detail));
  conn.addEventListener('live', (e) => {
    live = e.detail;
    if (tab === 'info' && $('#panel').classList.contains('open')) renderPanel();
  });
  conn.addEventListener('notice', (e) => toast(e.detail));
  conn.addEventListener('transport', (e) => {
    const ws = e.detail === 'ws';
    $('#video').classList.toggle('hidden', ws);
    $('#canvas').classList.toggle('hidden', !ws);
    layout();
  });
  conn.addEventListener('clip', async (e) => {
    try {
      await navigator.clipboard.writeText(e.detail);
      toast('Copied the PC clipboard');
    } catch {
      toast('The browser blocked clipboard access');
    }
  });
  conn.addEventListener('closed', (e) => endStream(e.detail.reason));
  conn.audioBufferMs = settings.audioBufferMs;
  conn.setVolume(settings.volume, settings.muted);
  conn.start(settings.transport, remoteSettings());

  input = new InputCapture({
    surface: $('#stage'),
    contentRect: () => ($('#canvas').classList.contains('hidden') ? $('#video') : $('#canvas')).getBoundingClientRect(),
    conn,
    settings,
    onHotkey,
  });
  input.attach();
  applyLocal();
}

function endStream(reason) {
  input?.detach();
  input = null;
  conn = null;
  closePanel();
  if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
  show('connect');
  if (reason) status(reason, true);
}

function disconnect() {
  const c = conn;
  endStream('');
  c?.close();
}

async function restartStream() {
  const saved = { address: conn.url, key: conn.key };
  disconnect();
  await connect(saved.address, saved.key);
}

// Picture layout

function layout() {
  const stage = $('#stage');
  const ws = !$('#canvas').classList.contains('hidden');
  const el = ws ? $('#canvas') : $('#video');
  const vw = ws ? el.width : el.videoWidth;
  const vh = ws ? el.height : el.videoHeight;
  const W = stage.clientWidth;
  const H = stage.clientHeight;
  if (!vw || !vh) {
    Object.assign(el.style, { left: '0px', top: '0px', width: W + 'px', height: H + 'px' });
    return;
  }
  let scale;
  if (settings.fit === 'cover') scale = Math.max(W / vw, H / vh);
  else if (settings.fit === 'native') scale = 1 / devicePixelRatio;
  else scale = Math.min(W / vw, H / vh);
  const w = vw * scale;
  const h = vh * scale;
  Object.assign(el.style, { width: w + 'px', height: h + 'px', left: (W - w) / 2 + 'px', top: (H - h) / 2 + 'px' });
}

function applyLocal() {
  const stage = $('#stage');
  stage.classList.toggle('pc-cursor', settings.cursorMode === 'pc' || settings.mouseMode === 'relative');
  stage.classList.toggle('pixelated', !settings.smooth);
  $('#hud').classList.toggle('hidden', settings.hud === 'off');
  conn?.setVolume(settings.volume, settings.muted);
  layout();
  updateBarButtons();
}

// Bar

const BAR = [
  { id: 'fullscreen', tip: 'Full screen', run: toggleFullscreen },
  { id: 'lock', tip: 'Lock mouse (games)', run: toggleLock },
  { id: 'sound', tip: 'Sound', run: () => setSetting('muted', !settings.muted) },
  { sep: true },
  { id: 'paste', tip: 'Send clipboard to PC', run: sendClipboard },
  { id: 'copy', tip: 'Copy PC clipboard', run: () => conn?.send({ t: 'clip-get' }) },
  { sep: true },
  { id: 'stats', tip: 'Stats overlay', run: cycleHud },
  { id: 'settings', tip: 'Settings', run: () => togglePanel() },
  { id: 'power', tip: 'Disconnect', run: disconnect },
];

function buildBar() {
  const box = $('#bar-buttons');
  box.innerHTML = '';
  for (const b of BAR) {
    if (b.sep) {
      box.insertAdjacentHTML('beforeend', '<span class="sep"></span>');
      continue;
    }
    const el = document.createElement('button');
    el.className = 'icon-btn';
    el.dataset.id = b.id;
    el.dataset.tip = b.tip;
    el.innerHTML = ICONS[b.id];
    el.addEventListener('click', (e) => {
      e.stopPropagation();
      b.run();
    });
    box.append(el);
  }
  updateBarButtons();
}

function updateBarButtons() {
  const btn = (id) => $(`#bar-buttons [data-id="${id}"]`);
  if (!btn('sound')) return;
  btn('sound').innerHTML = settings.muted ? ICONS.muted : ICONS.sound;
  btn('fullscreen').classList.toggle('on', !!document.fullscreenElement);
  btn('lock').classList.toggle('on', !!input?.locked);
  btn('stats').classList.toggle('on', settings.hud !== 'off');
  btn('settings').classList.toggle('on', $('#panel').classList.contains('open'));
}

let barTimer = 0;
function showBar(on) {
  clearTimeout(barTimer);
  $('#bar').classList.toggle('show', on);
}

function toggleFullscreen() {
  if (document.fullscreenElement) {
    document.exitFullscreen();
    return;
  }
  document.documentElement.requestFullscreen({ navigationUI: 'hide' }).then(() => {
    // Keyboard Lock lets Esc, Alt+Tab and the Super key reach the PC (Chromium only).
    if (settings.keyboardLock && navigator.keyboard?.lock) navigator.keyboard.lock().catch(() => {});
  }).catch(() => {});
}

function toggleLock() {
  if (input?.locked) document.exitPointerLock();
  else $('#stage').requestPointerLock({ unadjustedMovement: true }).catch(() => $('#stage').requestPointerLock());
}

async function sendClipboard() {
  try {
    const text = await navigator.clipboard.readText();
    conn?.send({ t: 'clip-set', text });
    toast(text ? 'Clipboard sent to the PC' : 'The clipboard is empty');
  } catch {
    toast('The browser blocked clipboard access');
  }
}

function cycleHud() {
  const order = ['off', 'compact', 'full'];
  setSetting('hud', order[(order.indexOf(settings.hud) + 1) % order.length]);
}

function onHotkey(code) {
  if (code === 'KeyM') togglePanel();
  else if (code === 'KeyF') toggleFullscreen();
  else if (code === 'KeyS') cycleHud();
  else if (code === 'KeyL') toggleLock();
  else if (code === 'KeyQ') disconnect();
  else if (code === 'lockchange') {
    $('#stage').classList.toggle('locked', !!input?.locked);
    updateBarButtons();
  }
}

// Stats

const ms = (v) => (v == null || !isFinite(v) ? '–' : v < 10 ? v.toFixed(1) : Math.round(v).toString());
const mbps = (kbps) => (kbps / 1000).toFixed(kbps >= 10000 ? 0 : 1);

function onStats(s) {
  lastStats = s;
  const { server, client, latency } = s;
  const total = latency.total;
  $('#bar-stats').innerHTML = `<b>${ms(total)}</b> ms · <b>${Math.round(client.fps)}</b> fps · <b>${mbps(server.videoKbps)}</b> Mbps`;

  if (settings.hud === 'compact') {
    $('#hud').innerHTML = `<b>${ms(total)} ms</b>  ${Math.round(client.fps)} fps  ${mbps(server.videoKbps)} Mbps`;
  } else if (settings.hud === 'full') {
    const path = server.transport === 'ws' ? 'HTTPS stream' : pathName(server.path);
    const lines = [
      ['Latency', `${ms(total)} ms end to end`],
      ['Network', `${ms(latency.network)} ms capture → received · RTT ${ms(server.rtt ?? s.clock.rtt)} ms`],
      ['Encode', `${ms(server.encodeMs)} ms ${server.encoder?.toUpperCase() || ''} · ${server.pipeline || ''}`],
      ['Decode', `${ms(latency.decode)} ms ${client.decoder || ''}`],
      ['Video', `${server.width}×${server.height} · ${Math.round(client.fps)}/${Math.round(server.fps)} fps · ${mbps(server.videoKbps)} Mbps`],
      ['Audio', `${Math.round(server.audioKbps)} kbps`],
      ['Loss', `${(client.lossPct ?? 0).toFixed(1)}% · ${client.framesDropped ?? 0} frames dropped`],
      ['Path', path],
    ];
    $('#hud').innerHTML = lines.map(([k, v]) => `<b>${k.padEnd(8)}</b>${v}`).join('\n');
  }
  if (tab === 'info' && $('#panel').classList.contains('open')) renderPanel();
}

function pathName(p) {
  if (!p) return 'Direct (UDP)';
  const kind = { host: 'local network', srflx: 'internet, direct', prflx: 'internet, direct', relay: 'relayed' }[p.remote] || p.remote;
  return `Direct UDP, ${kind}${p.remoteAddress ? ' · ' + p.remoteAddress : ''}`;
}

// Panel

function togglePanel(open = !$('#panel').classList.contains('open')) {
  $('#panel').classList.toggle('open', open);
  if (input) {
    // While the panel is open the keyboard belongs to the page.
    input.enabled = !open;
    if (open) conn?.input(['ka']);
  }
  if (open) {
    if (document.pointerLockElement) document.exitPointerLock();
    renderPanel();
    showBar(true);
  }
  updateBarButtons();
}

function closePanel() {
  togglePanel(false);
}

function setSetting(key, value) {
  settings[key] = value;
  saveSettings();
  const remote = ['output', 'width', 'fps', 'bitrate', 'encoder', 'cursorMode', 'audio', 'audioBitrate'];
  if (conn && remote.includes(key)) conn.setSettings(remoteSettings());
  if (key === 'transport' && conn) {
    restartStream();
    return;
  }
  if (key === 'audioBufferMs' && conn) {
    conn.audioBufferMs = value;
    conn.pc?.getReceivers().forEach((r) => {
      if (r.track.kind === 'audio' && 'jitterBufferTarget' in r) r.jitterBufferTarget = value;
    });
  }
  applyLocal();
}

function currentOutput() {
  return hello?.outputs.find((o) => o.name === settings.output) || hello?.outputs[0];
}

function schema() {
  const out = currentOutput();
  const refresh = Math.round(out?.refresh || 60);
  const fps = [30, 60, 90, 120, 144, 165, 240].filter((f) => f <= refresh + 1);
  const widths = [0];
  if (out) for (const w of [2560, 1920, 1600, 1280, 960]) if (w < out.width) widths.push(w);
  const encoderNames = { nvenc: 'NVENC', vaapi: 'VAAPI' };
  return {
    stream: [
      {
        title: 'Picture',
        items: [
          hello?.outputs.length > 1 && {
            key: 'output', label: 'Display', type: 'select',
            options: hello.outputs.map((o) => [o.name, `${o.name} · ${o.width}×${o.height} @ ${Math.round(o.refresh)} Hz`]),
          },
          {
            key: 'width', label: 'Resolution', type: 'select',
            options: widths.map((w) => [w, w === 0 ? `Native${out ? ` · ${out.width}×${out.height}` : ''}` : `${w}×${out ? Math.round((out.height * w) / out.width) & ~1 : ''}`]),
            hint: 'Native skips scaling and is the fastest path.',
          },
          { key: 'fps', label: 'Frame rate', type: 'segmented', options: fps.map((f) => [f, String(f)]) },
          {
            key: 'bitrate', label: 'Bitrate', type: 'range', min: 2000, max: 100000, step: 1000,
            format: (v) => `${v / 1000} Mbps`, hint: 'Higher is sharper. Lower it on slow networks.',
          },
          hello?.encoders.length > 1 && {
            key: 'encoder', label: 'Encoder', type: 'segmented', options: hello.encoders.map((e) => [e, encoderNames[e] || e]),
          },
        ],
      },
      {
        title: 'Connection',
        items: [
          {
            key: 'transport', label: 'Transport', type: 'segmented',
            options: [['auto', 'Auto'], ['webrtc', 'Direct'], ['ws', 'HTTPS']],
            hint: 'Direct is UDP and fastest. HTTPS works on networks that block it.',
          },
        ],
      },
      {
        title: 'View',
        items: [
          { key: 'fit', label: 'Scaling', type: 'segmented', options: [['contain', 'Fit'], ['cover', 'Fill'], ['native', '1:1']] },
          { key: 'smooth', label: 'Smooth scaling', type: 'toggle' },
          { key: 'hud', label: 'Stats overlay', type: 'segmented', options: [['off', 'Off'], ['compact', 'Compact'], ['full', 'Full']] },
        ],
      },
    ],
    input: [
      {
        title: 'Mouse',
        items: [
          {
            key: 'mouseMode', label: 'Mode', type: 'segmented', options: [['absolute', 'Desktop'], ['relative', 'Games']],
            hint: 'Games locks the pointer and sends raw movement. Click the stream to lock.',
          },
          { key: 'cursorMode', label: 'Cursor', type: 'segmented', options: [['local', 'This device'], ['pc', 'From the PC']], hint: 'This device draws the pointer instantly; From the PC shows its real shape.' },
          { key: 'scrollSpeed', label: 'Scroll speed', type: 'range', min: 0.25, max: 3, step: 0.25, format: (v) => `${v}×` },
          { key: 'invertScroll', label: 'Invert scrolling', type: 'toggle' },
        ],
      },
      {
        title: 'Keyboard',
        items: [
          { key: 'keyboardLock', label: 'System keys in full screen', type: 'toggle', hint: 'Esc, Alt+Tab and Super go to the PC (Chrome and Edge).' },
          { key: 'pasteSync', label: 'Send clipboard on Ctrl+V', type: 'toggle' },
        ],
      },
    ],
    audio: [
      {
        title: 'Sound',
        items: [
          { key: 'audio', label: 'Stream sound', type: 'toggle' },
          { key: 'volume', label: 'Volume', type: 'range', min: 0, max: 1, step: 0.01, format: (v) => `${Math.round(v * 100)}%` },
          { key: 'muted', label: 'Mute', type: 'toggle' },
          { key: 'audioBitrate', label: 'Quality', type: 'segmented', options: [64, 96, 128, 192, 256].map((k) => [k, String(k)]), hint: 'Opus kbps.' },
          { key: 'audioBufferMs', label: 'Buffer', type: 'segmented', options: [[0, 'Lowest'], [60, 'Steady']], hint: 'Steady trades about 60 ms for fewer crackles on bad Wi-Fi.' },
        ],
      },
    ],
  };
}

const TABS = [['stream', 'Stream'], ['input', 'Input'], ['audio', 'Audio'], ['info', 'Info']];

function renderPanel() {
  const tabs = $('#tabs');
  tabs.innerHTML = '';
  for (const [id, label] of TABS) {
    const b = document.createElement('button');
    b.className = 'tab' + (id === tab ? ' active' : '');
    b.textContent = label;
    b.onclick = () => {
      tab = id;
      renderPanel();
    };
    tabs.append(b);
  }
  $('#panel-close').innerHTML = ICONS.close;
  const body = $('#panel-body');
  const scroll = body.scrollTop;
  body.innerHTML = '';
  if (tab === 'info') renderInfo(body);
  else for (const group of schema()[tab]) body.append(renderGroup(group));
  body.scrollTop = scroll;
}

function renderGroup(group) {
  const g = document.createElement('section');
  g.className = 'group';
  g.innerHTML = `<h3>${group.title}</h3>`;
  for (const item of group.items.filter(Boolean)) g.append(renderSetting(item));
  return g;
}

function renderSetting(item) {
  const row = document.createElement('div');
  row.className = 'setting' + (item.type === 'toggle' ? ' inline' : '');
  const value = settings[item.key];
  const head = document.createElement('div');
  head.className = 'setting-head';
  head.innerHTML = `<span class="setting-label">${item.label}</span>`;
  row.append(head);

  if (item.type === 'toggle') {
    const l = document.createElement('label');
    l.className = 'row-check control';
    l.innerHTML = `<input type="checkbox" ${value ? 'checked' : ''}><span class="switch"></span>`;
    l.querySelector('input').onchange = (e) => setSetting(item.key, e.target.checked);
    head.append(l);
  } else if (item.type === 'segmented') {
    const seg = document.createElement('div');
    seg.className = 'segmented control';
    for (const [v, label] of item.options) {
      const b = document.createElement('button');
      b.textContent = label;
      b.className = String(v) === String(value) ? 'active' : '';
      b.onclick = () => {
        setSetting(item.key, typeof DEFAULTS[item.key] === 'number' ? Number(v) : v);
        renderPanel();
      };
      seg.append(b);
    }
    row.append(seg);
  } else if (item.type === 'select') {
    const sel = document.createElement('select');
    sel.className = 'select control';
    for (const [v, label] of item.options) sel.add(new Option(label, v, false, String(v) === String(value)));
    sel.onchange = () => setSetting(item.key, typeof DEFAULTS[item.key] === 'number' ? Number(sel.value) : sel.value);
    row.append(sel);
  } else if (item.type === 'range') {
    const out = document.createElement('span');
    out.className = 'setting-value';
    out.textContent = item.format(value);
    head.append(out);
    const r = document.createElement('input');
    r.type = 'range';
    r.className = 'control';
    Object.assign(r, { min: item.min, max: item.max, step: item.step, value });
    r.oninput = () => (out.textContent = item.format(Number(r.value)));
    r.onchange = () => setSetting(item.key, Number(r.value));
    row.append(r);
  }
  if (item.hint) row.insertAdjacentHTML('beforeend', `<div class="setting-hint">${item.hint}</div>`);
  return row;
}

const esc = (s) => String(s ?? '').replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' })[c]);
const gb = (b) => (b / 1024 ** 3).toFixed(1) + ' GB';
function duration(sec) {
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return d ? `${d} d ${h} h` : h ? `${h} h ${m} min` : `${m} min`;
}

function infoGroup(title, rows) {
  const r = rows.filter((x) => x && x[1] !== undefined && x[1] !== '');
  return `<section class="group"><h3>${title}</h3>${r.map(([k, v]) => `<div class="info-row"><span class="k">${k}</span><span class="v">${esc(v)}</span></div>`).join('')}</section>`;
}

function renderInfo(body) {
  const i = hello.info;
  const out = currentOutput();
  const s = lastStats?.server;
  const c = lastStats?.client;
  const lat = lastStats?.latency;
  let html = '';

  if (lat && s) {
    const parts = [
      ['Encode', s.encodeMs + (s.captureMs || 0)],
      ['Capture to received', lat.network],
      ['Decode and show', lat.decode],
      ['End to end', lat.total],
    ];
    const max = Math.max(16, ...parts.map((p) => p[1] || 0));
    html += `<section class="group"><h3>Latency</h3><div class="bars">${parts
      .map(([k, v]) => `<div class="lat"><span>${k}</span><span class="num">${ms(v)} ms</span><div class="track"><div class="fill" style="width:${Math.min(100, ((v || 0) / max) * 100)}%"></div></div></div>`)
      .join('')}</div></section>`;
    html += infoGroup('Stream', [
      ['Transport', s.transport === 'ws' ? 'HTTPS (WebSocket)' : pathName(s.path)],
      ['Round trip', `${ms(s.rtt ?? lastStats.clock.rtt)} ms`],
      ['Video', `${s.width}×${s.height} · ${Math.round(c.fps)} fps shown · ${Math.round(s.fps)} sent`],
      ['Bitrate', `${mbps(s.videoKbps)} Mbps video · ${Math.round(s.audioKbps)} kbps sound`],
      ['Encoder', `${s.encoder?.toUpperCase()} · ${s.pipeline} · ${ms(s.encodeMs)} ms`],
      ['Codec', c.codec],
      ['Decoder', c.decoder ? `${c.decoder}${c.powerEfficient ? ' (hardware)' : ''}` : ''],
      ['Loss', `${(c.lossPct ?? 0).toFixed(2)}% · ${c.framesDropped ?? 0} frames dropped`],
    ]);
  }

  html += infoGroup('This PC', [
    ['Name', i.host],
    ['System', i.os],
    ['Kernel', i.kernel],
    ['Desktop', i.session],
    ['Processor', `${i.cpu} · ${i.cores} threads`],
    ...i.gpus.map((g, n) => [n ? '' : 'Graphics', g]),
    ['NVIDIA driver', i.nvidia?.split(',')[1]?.trim()],
    out && ['Display', `${out.name} · ${out.width}×${out.height} @ ${out.refresh.toFixed(0)} Hz`],
    ['Sound output', hello.audioSink],
    ['Glass server', `v${hello.version}`],
  ]);

  if (live) {
    html += infoGroup('Now', [
      ['Uptime', duration(live.uptime)],
      ['Load', live.load.map((l) => l.toFixed(2)).join(' · ')],
      ['Memory', `${gb(live.memUsed)} of ${gb(live.memTotal)}`],
      live.gpu && ['GPU', `${live.gpu.temp} °C · ${live.gpu.util}% busy · encoder ${live.gpu.enc}%${live.gpu.power > 0 ? ` · ${live.gpu.power.toFixed(0)} W` : ''}`],
      live.battery && ['Battery', `${live.battery.percent}% · ${live.battery.status.toLowerCase()}`],
    ]);
  }

  html += `<section class="group"><h3>Shortcuts</h3><div class="keys">
    <kbd>Ctrl Alt Shift M</kbd><span>Settings</span>
    <kbd>Ctrl Alt Shift F</kbd><span>Full screen</span>
    <kbd>Ctrl Alt Shift L</kbd><span>Lock or free the mouse</span>
    <kbd>Ctrl Alt Shift S</kbd><span>Stats overlay</span>
    <kbd>Ctrl Alt Shift Q</kbd><span>Disconnect</span>
  </div></section>`;
  html += `<div class="panel-actions"><button class="ghost" id="forget">Forget this PC</button></div>`;
  body.innerHTML = html;
  $('#forget').onclick = () => {
    store.del('conn');
    toast('This device no longer remembers the key');
  };
}

// Wiring

$('#connect-form').addEventListener('submit', (e) => {
  e.preventDefault();
  connect($('#address').value.trim(), $('#key').value.trim());
});
$('#show-key').addEventListener('click', () => {
  const k = $('#key');
  k.type = k.type === 'password' ? 'text' : 'password';
  $('#show-key').textContent = k.type === 'password' ? 'Show' : 'Hide';
});
$('#panel-close').addEventListener('click', closePanel);
$('#edge').addEventListener('pointerenter', () => showBar(true));
$('#bar').addEventListener('pointerleave', () => {
  if (!$('#panel').classList.contains('open')) barTimer = setTimeout(() => showBar(false), 900);
});
$('#bar').addEventListener('pointerenter', () => clearTimeout(barTimer));
$('#stage').addEventListener('pointerdown', () => {
  conn?.media?.resume();
  $('#audio').play().catch(() => {});
  if ($('#panel').classList.contains('open')) closePanel();
});
$('#video').addEventListener('resize', layout);
$('#video').addEventListener('loadedmetadata', layout);
$('#canvas').addEventListener('resize', layout);
window.addEventListener('resize', layout);
document.addEventListener('fullscreenchange', () => {
  if (!document.fullscreenElement) navigator.keyboard?.unlock?.();
  updateBarButtons();
  layout();
});
window.addEventListener('beforeunload', () => conn?.close());

loadForm();
