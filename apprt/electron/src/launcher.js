// launchPurplish: starts ios-user headless with the embedding API, from Node (Electron main process).
// Returns the WebSocket URL a PurplishClient (renderer or main) connects to.
//
// Two ways to start:
//  - dev (default): native/tools/run.sh, which mounts the rootfs, builds / copies the overlay and passes the
//    extra args on. Pick the OS / device with `ios` / `device` (same as IOS= / DEVICE= for run.sh).
//  - direct: give `root` (and usually `overlay`, `devicetree`, `profile`); spawns `bin` itself. For a
//    packaged app that ships its own rootfs / overlay, already mounted or extracted.
//
// The emulator quits by itself when this process exits (--api-parent), so a crashed host app does not leave
// iOS running in the background.
import { spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const REPO = path.resolve(here, '../../..');

/**
 * @param {object} [o]
 * @param {string} [o.ios='6']        run.sh IOS= (6, 6.1.4, 5.1, 4.3, ...)
 * @param {string} [o.device]         run.sh DEVICE= (n90ap, n41ap, n94ap, n88ap, p105ap, ...)
 * @param {boolean} [o.noSetup=true]  skip Setup.app (run.sh NOSETUP=1)
 * @param {boolean} [o.keepOverlay=false] keep the last run's overlay (run.sh KEEPOV=1): state carries over
 * @param {string} [o.runScript]      path to run.sh (default: this repo's native/tools/run.sh)
 * @param {string} [o.bin]            ios-user binary (default ~/Developer/ios-user-build/ios-user)
 * @param {string} [o.root]           direct mode: mounted / extracted rootfs
 * @param {string} [o.overlay]        direct mode: writable overlay dir
 * @param {string} [o.devicetree]     direct mode: DeviceTree.bin
 * @param {string} [o.profile]        direct mode: --profile (ios6.1.3:n90ap)
 * @param {boolean} [o.gl=true]       --gl on|off
 * @param {boolean} [o.net=true]      --net on|off
 * @param {boolean} [o.window=false]  also show the emulator's own window (debugging)
 * @param {number} [o.port=0]         API port on 127.0.0.1 (0: pick a free one)
 * @param {string} [o.log]            log file (default <tmp>/purplish-<port>.log)
 * @param {string[]} [o.args=[]]      more ios-user args (before the guest path)
 * @param {object} [o.env={}]         more environment variables
 * @param {number} [o.readyTimeoutMs=180000] how long `ready` waits for the API port (first boot of a
 *                                    profile builds the overlay base first, ~2 min)
 */
export async function launchPurplish(o = {}) {
  const port = o.port || (await freePort());
  const token = randomBytes(16).toString('hex');
  const log = o.log ?? path.join(os.tmpdir(), `purplish-${port}.log`);
  const args = [
    ...(o.window ? [] : ['--headless']),
    '--api', `127.0.0.1:${port}`,
    '--api-parent', String(process.pid),
    '--gl', o.gl === false ? 'off' : 'on',
    '--net', o.net === false ? 'off' : 'on',
    ...(o.args ?? []),
  ];
  const env = { ...process.env, ...o.env, PURPLISH_API_TOKEN: token };
  const bin = o.bin ?? path.join(os.homedir(), 'Developer/ios-user-build/ios-user');
  let child;
  if (o.root) {
    const full = [
      '--root', o.root,
      ...(o.overlay ? ['--overlay', o.overlay] : []),
      ...(o.devicetree ? ['--devicetree', o.devicetree] : []),
      ...(o.profile ? ['--profile', o.profile] : []),
      ...args,
      '/sbin/launchd',
    ];
    // Log straight to a file: an unread pipe would fill and stall the emulator.
    const fd = fs.openSync(log, 'a');
    child = spawn(bin, full, { env, stdio: ['ignore', fd, fd], detached: true });
    fs.closeSync(fd);
  } else {
    const script = o.runScript ?? path.join(REPO, 'native/tools/run.sh');
    Object.assign(env, {
      IOS: String(o.ios ?? '6'),
      NOSETUP: o.noSetup === false ? '0' : '1',
      KEEPOV: o.keepOverlay ? '1' : '0',
      LOG: log,
      BIN: bin,
      ...(o.device ? { DEVICE: o.device } : {}),
    });
    // run.sh writes the emulator's output to LOG itself; its own few lines are dropped.
    child = spawn('/bin/bash', [script, ...args], { env, stdio: 'ignore', detached: true });
  }
  // detached: own process group, so stop() reaches run.sh and ios-user both.

  const url = `ws://127.0.0.1:${port}/?token=${token}`;
  const exited = new Promise((res) => child.once('exit', (code, signal) => res({ code, signal })));
  const ready = waitForPort(port, o.readyTimeoutMs ?? 180000, exited).then(() => url);

  return {
    url,
    port,
    token,
    log,
    child,
    /** Resolves with the URL once the API port accepts connections; rejects if the emulator exits first. */
    ready,
    /** Resolves when the emulator process (or run.sh) has exited. */
    exited,
    /** Ends the emulator: SIGTERM to its process group, SIGKILL after `graceMs`. Prefer client.quit(). */
    async stop(graceMs = 3000) {
      if (child.exitCode != null || child.signalCode != null) return exited;
      try { process.kill(-child.pid, 'SIGTERM'); } catch {}
      const t = setTimeout(() => { try { process.kill(-child.pid, 'SIGKILL'); } catch {} }, graceMs);
      const r = await exited;
      clearTimeout(t);
      return r;
    },
  };
}

function freePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.unref();
    s.on('error', reject);
    s.listen(0, '127.0.0.1', () => {
      const { port } = s.address();
      s.close(() => resolve(port));
    });
  });
}

function waitForPort(port, timeoutMs, exited) {
  const t0 = Date.now();
  let gone = null;
  exited.then((r) => (gone = r));
  return new Promise((resolve, reject) => {
    const tryOnce = () => {
      if (gone) return reject(new Error(`emulator exited before the API came up (${JSON.stringify(gone)})`));
      if (Date.now() - t0 > timeoutMs) return reject(new Error(`API port ${port} not up after ${timeoutMs} ms`));
      const s = net.connect(port, '127.0.0.1');
      s.once('connect', () => { s.destroy(); resolve(); });
      s.once('error', () => { s.destroy(); setTimeout(tryOnce, 250); });
    };
    tryOnce();
  });
}
