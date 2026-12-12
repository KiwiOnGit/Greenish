// three.js glue for PurplishClient: the device screen as a texture on any mesh, and pointer input on that
// mesh turned into touches. `three` is a peer dependency (the host app's own copy).
//
//   const screen = new PurplishScreen(client);
//   phoneScreenMesh.material.map = screen.texture;            // or: scene.add(screen.createMesh(0.06))
//   const detach = screen.attachPointer({ domElement: renderer.domElement, camera, mesh: phoneScreenMesh });
//
// The texture is sRGB, uploaded only when a new frame arrived. Its UVs follow three's usual convention
// (u right, v up), so a mesh with standard UVs (PlaneGeometry) shows it upright.
import * as THREE from 'three';

export class PurplishScreen {
  /**
   * @param {import('./client.js').PurplishClient} client
   * @param {object} [opts]
   * @param {number} [opts.width] / [opts.height] initial size before hello (default 640x960)
   */
  constructor(client, opts = {}) {
    this.client = client;
    this.width = client.width || opts.width || 640;
    this.height = client.height || opts.height || 960;
    this._alloc(this.width, this.height);
    this._offs = [
      client.on('hello', (h) => { if (h.width !== this.width || h.height !== this.height) this._alloc(h.width, h.height); }),
      client.on('frame', (f) => this._copy(f)),
    ];
  }

  _alloc(w, h) {
    this.width = w;
    this.height = h;
    this.data = new Uint8Array(w * h * 4);
    for (let i = 3; i < this.data.length; i += 4) this.data[i] = 255;
    const old = this.texture;
    this.texture = new THREE.DataTexture(this.data, w, h, THREE.RGBAFormat, THREE.UnsignedByteType);
    this.texture.colorSpace = THREE.SRGBColorSpace;
    this.texture.minFilter = THREE.LinearFilter;
    this.texture.magFilter = THREE.LinearFilter;
    this.texture.generateMipmaps = false;
    this.texture.needsUpdate = true;
    if (old) {
      // Materials that used the old texture move to the new one (device switched to another screen size).
      for (const m of this._materials ?? []) if (m.map === old) { m.map = this.texture; m.needsUpdate = true; }
      old.dispose();
    }
  }

  // The client keeps rows top-first; GL wants the bottom row first. Copy only the rows that changed, flipped.
  _copy(f) {
    if (f.width !== this.width || f.height !== this.height) this._alloc(f.width, f.height);
    const rowBytes = f.width * 4;
    for (let y = f.y0; y < f.y0 + f.rows; y++) {
      const src = y * rowBytes, dst = (f.height - 1 - y) * rowBytes;
      this.data.set(f.pixels.subarray(src, src + rowBytes), dst);
    }
    this.texture.needsUpdate = true;
  }

  /** A plane of `widthMeters` with the screen's aspect, unlit (screens glow). */
  createMesh(widthMeters = 0.06) {
    const geo = new THREE.PlaneGeometry(widthMeters, (widthMeters * this.height) / this.width);
    const mat = new THREE.MeshBasicMaterial({ map: this.texture, toneMapped: false });
    (this._materials ??= []).push(mat);
    return new THREE.Mesh(geo, mat);
  }

  /** Lets the screen swap textures on its materials when the device size changes. */
  track(material) { (this._materials ??= []).push(material); }

  /**
   * Hit UV (from a raycast on a mesh that shows this.texture) -> screen pixel, or null when off the screen.
   * Goes through the texture's own transform (offset / repeat / rotation / flipY), so meshes that map
   * only part of their UV space onto the screen work as long as the texture transform says so.
   */
  uvToPixel(uv) {
    if (!uv) return null;
    const t = this.texture;
    t.updateMatrix();
    const p = uv.clone().applyMatrix3(t.matrix);
    if (p.x < 0 || p.x > 1 || p.y < 0 || p.y > 1) return null;
    // Data row 0 (bottom of the texture) is the screen's last row.
    const v = t.flipY ? p.y : 1 - p.y;
    return { x: Math.min(this.width - 1, Math.floor(p.x * this.width)), y: Math.min(this.height - 1, Math.floor(v * this.height)) };
  }

  /**
   * Mouse / touch / pen on `mesh` -> device touches. Each pointer is its own finger (multitouch on a touch
   * screen or trackpad pointer events). While a finger is down it keeps tracking with pointer capture; if it
   * slides off the mesh it holds the last point on it. Returns a function that removes the listeners.
   *
   * @param {object} o
   * @param {HTMLElement} o.domElement   usually renderer.domElement
   * @param {THREE.Camera} o.camera
   * @param {THREE.Object3D} o.mesh      the object showing the screen (its descendants are tested too)
   * @param {boolean} [o.consume=true]   stop the event when it lands on the screen (keeps OrbitControls still)
   * @param {(e: PointerEvent) => boolean} [o.filter]  return false to ignore an event
   */
  attachPointer({ domElement, camera, mesh, consume = true, filter }) {
    const ray = new THREE.Raycaster();
    const ndc = new THREE.Vector2();
    const down = new Map(); // pointerId -> {x, y}
    const hit = (e) => {
      const r = domElement.getBoundingClientRect();
      ndc.set(((e.clientX - r.left) / r.width) * 2 - 1, -((e.clientY - r.top) / r.height) * 2 + 1);
      ray.setFromCamera(ndc, camera);
      const h = ray.intersectObject(mesh, true)[0];
      return h ? this.uvToPixel(h.uv) : null;
    };
    const fid = (e) => e.pointerId & 0xffff;
    const onDown = (e) => {
      if (filter && !filter(e)) return;
      if (e.pointerType === 'mouse' && e.button !== 0) return;
      const p = hit(e);
      if (!p) return;
      down.set(e.pointerId, p);
      domElement.setPointerCapture?.(e.pointerId);
      this.client.touch('began', p.x, p.y, fid(e));
      if (consume) { e.stopImmediatePropagation(); e.preventDefault(); }
    };
    const onMove = (e) => {
      if (!down.has(e.pointerId)) return;
      const p = hit(e) ?? down.get(e.pointerId);
      down.set(e.pointerId, p);
      this.client.touch('moved', p.x, p.y, fid(e));
      if (consume) e.stopImmediatePropagation();
    };
    const onUp = (e) => {
      if (!down.has(e.pointerId)) return;
      const p = hit(e) ?? down.get(e.pointerId);
      down.delete(e.pointerId);
      this.client.touch('ended', p.x, p.y, fid(e));
      domElement.releasePointerCapture?.(e.pointerId);
      if (consume) e.stopImmediatePropagation();
    };
    const onBlur = () => {
      for (const [id, p] of down) this.client.touch('ended', p.x, p.y, id & 0xffff);
      down.clear();
    };
    // Capture phase: runs before OrbitControls' own pointerdown on the same element.
    domElement.addEventListener('pointerdown', onDown, { capture: true });
    domElement.addEventListener('pointermove', onMove, { capture: true });
    domElement.addEventListener('pointerup', onUp, { capture: true });
    domElement.addEventListener('pointercancel', onUp, { capture: true });
    window.addEventListener('blur', onBlur);
    if (getComputedStyle(domElement).touchAction === 'auto') domElement.style.touchAction = 'none';
    return () => {
      onBlur();
      domElement.removeEventListener('pointerdown', onDown, { capture: true });
      domElement.removeEventListener('pointermove', onMove, { capture: true });
      domElement.removeEventListener('pointerup', onUp, { capture: true });
      domElement.removeEventListener('pointercancel', onUp, { capture: true });
      window.removeEventListener('blur', onBlur);
    };
  }

  /**
   * Keys -> hardware buttons while `target` has focus: H home, P power, = / + volume up, - volume down.
   * Returns a function that removes the listeners.
   */
  attachKeys(target = window, map = { h: 'home', p: 'power', '=': 'volumeUp', '+': 'volumeUp', '-': 'volumeDown' }) {
    const on = (down) => (e) => {
      if (e.repeat || e.metaKey || e.ctrlKey || e.altKey) return;
      const b = map[e.key.toLowerCase()];
      if (!b) return;
      this.client.button(b, down);
      e.preventDefault();
    };
    const kd = on(true), ku = on(false);
    target.addEventListener('keydown', kd);
    target.addEventListener('keyup', ku);
    return () => { target.removeEventListener('keydown', kd); target.removeEventListener('keyup', ku); };
  }

  dispose() {
    for (const off of this._offs) off();
    this.texture.dispose();
  }
}
