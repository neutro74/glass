import { linuxKey } from './keys.js';

const BUTTONS = { 0: 0, 1: 1, 2: 2, 3: 3, 4: 4 }; // left, middle, right, back, forward

// Mouse, wheel and keyboard on the stream surface, sent to the PC.
export class InputCapture {
  constructor({ surface, contentRect, conn, settings, onHotkey }) {
    this.surface = surface;
    this.contentRect = contentRect;
    this.conn = conn;
    this.settings = settings;
    this.onHotkey = onHotkey;
    this.enabled = true;
    this.handlers = [];
  }

  on(target, type, fn, opts) {
    target.addEventListener(type, fn, opts);
    this.handlers.push(() => target.removeEventListener(type, fn, opts));
  }

  attach() {
    const s = this.surface;
    const moveEvent = 'onpointerrawupdate' in s ? 'pointerrawupdate' : 'pointermove';
    this.on(s, moveEvent, (e) => this.move(e));
    this.on(s, 'pointerdown', (e) => this.button(e, true));
    this.on(s, 'pointerup', (e) => this.button(e, false));
    this.on(s, 'contextmenu', (e) => e.preventDefault());
    this.on(s, 'wheel', (e) => this.wheel(e), { passive: false });
    this.on(window, 'keydown', (e) => this.key(e, true), { capture: true });
    this.on(window, 'keyup', (e) => this.key(e, false), { capture: true });
    this.on(window, 'blur', () => this.conn.input(['ka']));
    this.on(document, 'visibilitychange', () => document.hidden && this.conn.input(['ka']));
    this.on(document, 'pointerlockchange', () => this.onHotkey?.('lockchange'));
  }

  detach() {
    this.handlers.forEach((off) => off());
    this.handlers = [];
    if (document.pointerLockElement) document.exitPointerLock();
  }

  get locked() {
    return document.pointerLockElement === this.surface;
  }

  position(e) {
    const r = this.contentRect();
    if (!r.width || !r.height) return null;
    return [(e.clientX - r.left) / r.width, (e.clientY - r.top) / r.height];
  }

  move(e) {
    if (!this.enabled) return;
    if (this.locked) {
      if (e.movementX || e.movementY) this.conn.input(['r', e.movementX, e.movementY]);
      return;
    }
    if (this.settings.mouseMode === 'relative') return;
    const p = this.position(e);
    if (p) this.conn.input(['m', p[0], p[1]], true);
  }

  button(e, down) {
    if (!this.enabled) return;
    e.preventDefault();
    if (down) this.surface.setPointerCapture?.(e.pointerId);
    if (down && this.settings.mouseMode === 'relative' && !this.locked) {
      this.surface.requestPointerLock({ unadjustedMovement: true }).catch(() => this.surface.requestPointerLock());
      return;
    }
    if (!this.locked) {
      // The click must land where the pointer is, even if a lossy move was dropped.
      const p = this.position(e);
      if (p) this.conn.input(['m', p[0], p[1]]);
    }
    const b = BUTTONS[e.button];
    if (b !== undefined) this.conn.input(['b', b, down ? 1 : 0]);
  }

  wheel(e) {
    if (!this.enabled) return;
    e.preventDefault();
    const inv = this.settings.invertScroll ? -1 : 1;
    const speed = this.settings.scrollSpeed ?? 1;
    const notchY = e.wheelDeltaY && Math.abs(e.wheelDeltaY) % 120 === 0 ? -e.wheelDeltaY / 120 : 0;
    const notchX = e.wheelDeltaX && Math.abs(e.wheelDeltaX) % 120 === 0 ? -e.wheelDeltaX / 120 : 0;
    if (e.deltaMode === 1) {
      // Lines (Firefox mouse wheels): three lines per notch.
      const n = (d) => (d ? Math.sign(d) * Math.max(1, Math.round(Math.abs(d) / 3)) : 0);
      this.conn.input(['w', n(e.deltaX) * inv, n(e.deltaY) * inv]);
    } else if (e.deltaMode === 0 && (notchY || notchX) && e.deltaX * e.deltaY === 0) {
      this.conn.input(['w', notchX * inv, notchY * inv]);
    } else {
      const k = e.deltaMode === 2 ? 400 : 1;
      this.conn.input(['s', e.deltaX * k * speed * inv, e.deltaY * k * speed * inv]);
    }
  }

  async key(e, down) {
    if (!this.enabled) return;
    if (e.ctrlKey && e.altKey && e.shiftKey && down && ['KeyM', 'KeyF', 'KeyS', 'KeyL', 'KeyQ'].includes(e.code)) {
      e.preventDefault();
      e.stopPropagation();
      this.conn.input(['ka']);
      this.onHotkey?.(e.code);
      return;
    }
    const code = linuxKey(e.code);
    if (!code) return;
    e.preventDefault();
    e.stopPropagation();
    if (e.repeat) return;
    const pushClipboard = down && this.settings.pasteSync && e.code === 'KeyV' && (e.ctrlKey || e.metaKey);
    // Queued so a key-up never overtakes its key-down while the clipboard is read.
    this.keyQueue = (this.keyQueue || Promise.resolve()).then(async () => {
      if (pushClipboard) {
        try {
          const text = await navigator.clipboard.readText();
          if (text) this.conn.send({ t: 'clip-set', text });
        } catch {}
      }
      this.conn.input(['k', code, down ? 1 : 0]);
    });
  }
}
