// End-to-end check without Electron: boot iOS headless with --api, wait for the first frame, check the
// frame stream against the emulator's own PNG, unlock with a swipe, see the screen change, quit.
//   node test/smoke.mjs [IOS] [DEVICE]          (defaults: 6, n90ap; needs the rootfs run.sh uses)
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import zlib from 'node:zlib';
import { launchPurplish } from '../src/launcher.js';
import { PurplishClient } from '../src/client.js';

const [ios = '6', device] = process.argv.slice(2);
const out = fs.mkdtempSync(path.join(os.tmpdir(), 'purplish-smoke-'));
const emu = await launchPurplish({ ios, device, log: path.join(out, 'run.log') });
console.log('log:', emu.log);
const fail = async (msg) => { console.error('FAIL:', msg); await emu.stop(); process.exit(1); };
const timeout = (ms, what) => new Promise((_, rej) => setTimeout(() => rej(new Error('timeout: ' + what)), ms));

try {
  const url = await emu.ready;
  console.log('api up:', url.replace(/token=.*/, 'token=…'));
  const c = new PurplishClient(url);
  const hello = await Promise.race([c.ready, timeout(10000, 'hello')]);
  console.log('hello:', hello);
  let frames = 0, bytes = 0, partial = 0;
  c.on('frame', (f) => { frames++; bytes += f.rows * f.width * 4; if (f.rows < f.height) partial++; });

  // Wait for the lock screen: most of the screen lit (the boot Apple logo is mostly black).
  const lit = () => {
    const p = c.pixels; let n = 0, on = 0;
    for (let i = 0; i < p.length; i += 4 * 97, n++) if (p[i] + p[i + 1] + p[i + 2] > 30) on++;
    return on > n * 0.3;
  };
  const waitFor = (pred, ms, what) => Promise.race([
    new Promise((res) => { const off = c.on('frame', () => { if (pred()) { off(); res(); } }); if (pred()) { off(); res(); } }),
    timeout(ms, what),
  ]);
  await waitFor(lit, 240000, 'lit screen');
  console.log(`lit after ${frames} frames`);
  await new Promise((r) => setTimeout(r, 1500)); // let the lock screen settle (it sleeps after ~8 s idle)

  // Frame stream vs the emulator's own PNG of the same moment (take both while the screen is still).
  const png = path.join(out, 'api.png');
  await c.savePNG(png);
  await new Promise((r) => setTimeout(r, 500));
  const diff = comparePng(png, c.pixels, c.width, c.height);
  console.log(`stream vs png: ${diff.toFixed(4)} of pixels differ`);
  if (diff > 0.01) await fail('stream does not match the PNG');

  // Wake (Home), then unlock: slide from the left of the slider to the right (iPhone 4 coordinates, scaled).
  await c.press('home');
  await new Promise((r) => setTimeout(r, 1000));
  const before2 = Buffer.from(c.pixels);
  const sx = c.width / 640, sy = c.height / 960;
  await c.swipe(115 * sx, c.height - 97 * sy, 600 * sx, c.height - 97 * sy, 400);
  const changed = () => { let n = 0; for (let i = 0; i < before2.length; i += 4 * 13) if (before2[i] !== c.pixels[i]) n++; return n > before2.length / (4 * 13) / 4; };
  await waitFor(changed, 20000, 'screen change after unlock swipe');
  await new Promise((r) => setTimeout(r, 3000));
  await c.savePNG(path.join(out, 'after-unlock.png'));
  console.log(`after unlock: ${frames} frames, ${partial} partial, ${(bytes / 1048576).toFixed(1)} MB pulled`);

  c.press('home');
  const exit = new Promise((res) => c.on('exit', res));
  c.quit();
  console.log('exit event:', await Promise.race([exit, timeout(10000, 'exit event')]));
  console.log('PASS, screenshots in', out);
  await emu.exited;
  process.exit(0);
} catch (e) {
  await fail(e.message);
}

// Fraction of pixels whose RGB differs by more than 2 between an 8-bit RGB(A) PNG and the RGBA buffer.
function comparePng(file, rgba, w, h) {
  const buf = fs.readFileSync(file);
  let pos = 8, width = 0, height = 0, ctype = 0;
  const idat = [];
  while (pos < buf.length) {
    const len = buf.readUInt32BE(pos), type = buf.toString('ascii', pos + 4, pos + 8);
    const data = buf.subarray(pos + 8, pos + 8 + len);
    if (type === 'IHDR') { width = data.readUInt32BE(0); height = data.readUInt32BE(4); ctype = data[9]; }
    if (type === 'IDAT') idat.push(data);
    pos += 12 + len;
  }
  if (width !== w || height !== h) return 1;
  const bpp = ctype === 6 ? 4 : 3;
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const stride = w * bpp;
  const img = Buffer.alloc(h * stride);
  let prev = Buffer.alloc(stride);
  for (let y = 0; y < h; y++) {
    const f = raw[y * (stride + 1)], line = raw.subarray(y * (stride + 1) + 1, (y + 1) * (stride + 1));
    const cur = img.subarray(y * stride, (y + 1) * stride);
    for (let i = 0; i < stride; i++) {
      const a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
      let v = line[i];
      if (f === 1) v += a; else if (f === 2) v += b; else if (f === 3) v += (a + b) >> 1;
      else if (f === 4) { const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c); v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }
      cur[i] = v & 255;
    }
    prev = cur;
  }
  let bad = 0;
  for (let i = 0; i < w * h; i++)
    for (let k = 0; k < 3; k++) if (Math.abs(img[i * bpp + k] - rgba[i * 4 + k]) > 2) { bad++; break; }
  return bad / (w * h);
}
