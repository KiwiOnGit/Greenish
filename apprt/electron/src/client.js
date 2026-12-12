// PurplishClient: talks to a running ios-user started with --api (native/host/api.cpp).
// Plain ES module, no dependencies. Runs in a browser / Electron renderer, and in Node 22+ (global WebSocket).
//
//   const c = new PurplishClient(url);               // url = ws://127.0.0.1:PORT/?token=TOKEN
//   c.on('frame', f => ...);                          // f.pixels: RGBA, top row first, width*height*4
//   await c.ready;                                    // hello received (width / height / scale known)
//   c.tap(320, 480); c.press('home');
//
// Coordinates are screen pixels of the emulated device (0..width-1, 0..height-1), top-left origin, portrait.

const MAGIC = 0x4d524650; // "PFRM" little endian

export class PurplishClient {
  /**
   * @param {string} url ws://host:port/?token=...
   * @param {object} [opts]
   * @param {boolean} [opts.frames=true]      pull frames (false: input only)
   * @param {number}  [opts.maxFps=0]         cap on frames pulled per second (0: as fast as the guest draws)
   * @param {boolean} [opts.reconnect=true]   reconnect after a drop or an iOS reboot (not after exit / close())
   */
  constructor(url, opts = {}) {
    this.url = url;
    this.opts = { frames: true, maxFps: 0, reconnect: true, ...opts };
    this.width = 0;
    this.height = 0;
    this.scale = 1;
    this.profile = '';
    this.seq = 0;            // seq of the frame in `pixels`
    this.pixels = null;      // Uint8Array RGBA, kept and patched in place (only changed rows arrive)
    this.connected = false;
    this._listeners = new Map();
    this._closed = false;
    this._exited = false;
    this._backoff = 250;
    this._nextId = 1;
    this._pending = new Map();
    this._lastPull = 0;
    this._fingers = new Map(); // id -> last {x,y}, for releaseAll()
    this.ready = new Promise((res) => (this._resolveReady = res));
    this._open();
  }

  // ---- events: hello, frame, firstFrame, exit, restart, connect, disconnect, error ----
  on(type, fn) {
    if (!this._listeners.has(type)) this._listeners.set(type, new Set());
    this._listeners.get(type).add(fn);
    return () => this.off(type, fn);
  }
  off(type, fn) { this._listeners.get(type)?.delete(fn); }
  _emit(type, arg) {
    for (const fn of this._listeners.get(type) ?? []) {
      try { fn(arg); } catch (e) { console.error('[purplish]', type, 'listener:', e); }
    }
  }

  // ---- connection ----
  _open() {
    if (this._closed) return;
    const ws = new WebSocket(this.url);
    ws.binaryType = 'arraybuffer';
    this.ws = ws;
    ws.onopen = () => { this.connected = true; this._backoff = 250; this._emit('connect'); };
    ws.onmessage = (ev) => {
      if (typeof ev.data === 'string') this._text(ev.data);
      else this._frame(ev.data);
    };
    ws.onerror = () => {}; // followed by onclose
    ws.onclose = () => {
      const was = this.connected;
      this.connected = false;
      if (was) this._emit('disconnect');
      for (const [, p] of this._pending) p.reject(new Error('disconnected'));
      this._pending.clear();
      if (this._closed || this._exited || !this.opts.reconnect) return;
      setTimeout(() => this._open(), this._backoff);
      this._backoff = Math.min(this._backoff * 2, 2000);
    };
  }

  /** Close the connection (the emulator keeps running). */
  close() {
    this._closed = true;
    this.ws?.close();
  }

  _send(obj) {
    if (this.ws?.readyState !== 1) return false;
    this.ws.send(JSON.stringify(obj));
    return true;
  }

  _request(obj) {
    const id = this._nextId++;
    return new Promise((resolve, reject) => {
      if (!this._send({ ...obj, id })) return reject(new Error('not connected'));
      this._pending.set(id, { resolve, reject });
    });
  }

  _text(data) {
    let m;
    try { m = JSON.parse(data); } catch { return; }
    if (m.id != null && this._pending.has(m.id)) {
      const p = this._pending.get(m.id);
      this._pending.delete(m.id);
      if (m.type === 'error') p.reject(new Error(m.error)); else p.resolve(m);
      return;
    }
    switch (m.type) {
      case 'hello':
        this.width = m.width;
        this.height = m.height;
        this.scale = m.scale;
        this.profile = m.profile;
        if (!this.pixels || this.pixels.length !== m.width * m.height * 4) {
          this.pixels = new Uint8Array(m.width * m.height * 4);
          for (let i = 3; i < this.pixels.length; i += 4) this.pixels[i] = 255;
        }
        this.seq = 0; // new connection: the server sends a whole frame first
        this._resolveReady(m);
        this._emit('hello', m);
        if (this.opts.frames) this._pull();
        break;
      case 'firstFrame': this._emit('firstFrame'); break;
      case 'restart': this._emit('restart'); break;
      case 'exit': this._exited = true; this._emit('exit', m); break;
      case 'error': this._emit('error', new Error(m.error)); break;
    }
  }

  _pull() {
    const go = () => { this._lastPull = performance.now(); this._send({ op: 'frame', after: this.seq }); };
    const min = this.opts.maxFps > 0 ? 1000 / this.opts.maxFps : 0;
    const wait = this._lastPull + min - performance.now();
    if (wait > 1) setTimeout(go, wait); else go();
  }

  _frame(buf) {
    const dv = new DataView(buf);
    if (buf.byteLength < 16 || dv.getUint32(0, true) !== MAGIC) return;
    const seq = dv.getUint32(4, true);
    const w = dv.getUint16(8, true), h = dv.getUint16(10, true);
    const y0 = dv.getUint16(12, true), rows = dv.getUint16(14, true);
    if (w !== this.width || h !== this.height || !this.pixels) return;
    this.pixels.set(new Uint8Array(buf, 16, rows * w * 4), y0 * w * 4);
    this.seq = seq;
    this._emit('frame', { pixels: this.pixels, width: w, height: h, seq, y0, rows });
    if (this.opts.frames) this._pull();
  }

  // ---- input ----
  /** One finger. phase: 'began' | 'moved' | 'ended'. id: any number, stable while the finger is down. */
  touch(phase, x, y, id = 0) {
    if (phase === 'ended' || phase === 'cancelled') this._fingers.delete(id); else this._fingers.set(id, { x, y });
    return this._send({ op: 'touch', touches: [{ id, phase, x: Math.round(x), y: Math.round(y) }] });
  }
  /** Several fingers changed in one event: [{id, phase, x, y}, ...] */
  touches(list) {
    for (const t of list) {
      if (t.phase === 'ended' || t.phase === 'cancelled') this._fingers.delete(t.id); else this._fingers.set(t.id, { x: t.x, y: t.y });
    }
    return this._send({ op: 'touch', touches: list.map((t) => ({ ...t, x: Math.round(t.x), y: Math.round(t.y) })) });
  }
  /** Lift every finger still down (focus lost, pointer left the window). */
  releaseAll() {
    const list = [...this._fingers].map(([id, p]) => ({ id, phase: 'ended', x: p.x, y: p.y }));
    if (list.length) this.touches(list);
  }
  async tap(x, y, ms = 80) {
    this.touch('began', x, y, 900);
    await sleep(ms);
    this.touch('ended', x, y, 900);
  }
  async swipe(x0, y0, x1, y1, ms = 300) {
    const steps = Math.max(2, Math.round(ms / 16));
    this.touch('began', x0, y0, 901);
    for (let s = 1; s <= steps; s++) {
      await sleep(ms / steps);
      this.touch('moved', x0 + ((x1 - x0) * s) / steps, y0 + ((y1 - y0) * s) / steps, 901);
    }
    await sleep(30);
    this.touch('ended', x1, y1, 901);
  }
  /** Hardware button: home | power | volumeUp | volumeDown | ringer (down = ring) | homePress */
  button(name, down) { return this._send({ op: 'button', button: name, down }); }
  async press(name, ms = 100) {
    this.button(name, true);
    await sleep(ms);
    this.button(name, false);
  }
  /** Motion sample, device frame (portrait: +x right, +y up, +z out of the screen). g, rad/s, µT. */
  motion({ accel, gyro, mag } = {}) { return this._send({ op: 'motion', accel, gyro, mag }); }
  battery(percent, { charging = false, external = false } = {}) {
    return this._send({ op: 'battery', percent, charging, external });
  }
  /** Writes a PNG of the current screen on the emulator's machine. path must be absolute. */
  async savePNG(path) {
    const r = await this._request({ op: 'png', path });
    if (!r.ok) throw new Error('png failed: ' + path);
  }
  /** Ends the emulator process (clean exit). */
  quit() { return this._send({ op: 'quit' }); }
}

function sleep(ms) { return new Promise((r) => setTimeout(r, ms)); }
