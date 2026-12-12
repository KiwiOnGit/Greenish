// Electron main: start the emulator, hand the renderer its API URL, quit it with the window.
//   cd apprt/electron/examples/electron && npm install && npm start
//   IOS=6 DEVICE=n41ap npm start     (any profile run.sh knows)
import { app, BrowserWindow, ipcMain } from 'electron';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { launchPurplish } from '../../src/launcher.js';
import { PurplishClient } from '../../src/client.js';

const here = path.dirname(fileURLToPath(import.meta.url));
let emu;

app.whenReady().then(async () => {
  emu = await launchPurplish({ ios: process.env.IOS ?? '6', device: process.env.DEVICE });
  console.log('purplish log:', emu.log);
  ipcMain.handle('purplish:url', () => emu.ready);
  const win = new BrowserWindow({
    width: 1100,
    height: 800,
    webPreferences: { preload: path.join(here, 'preload.cjs'), contextIsolation: true, sandbox: true },
  });
  win.loadFile(path.join(here, 'index.html'));
  win.webContents.on('console-message', (e) => console.log('[renderer]', e.message));
  // SHOT=/abs/file.png: self-test. Captures the window SHOT_AFTER seconds (default 60) after start, then quits.
  if (process.env.SHOT) {
    const after = Number(process.env.SHOT_AFTER ?? 60) * 1000;
    // 8 s before the shot: wake with Home from a main-process client, then slide to unlock with mouse
    // events on the 3D screen (renderer: raycast -> touches). Points are for the default camera / window.
    setTimeout(async () => {
      const c = new PurplishClient(await emu.ready, { frames: false });
      await c.ready;
      await c.press('home');
      await new Promise((r) => setTimeout(r, 1500));
      const y = 497, x0 = 488, x1 = 640, wc = win.webContents;
      wc.sendInputEvent({ type: 'mouseDown', x: x0, y, button: 'left', clickCount: 1 });
      for (let i = 1; i <= 20; i++) {
        await new Promise((r) => setTimeout(r, 16));
        wc.sendInputEvent({ type: 'mouseMove', x: x0 + ((x1 - x0) * i) / 20, y, button: 'left', buttons: 1 });
      }
      wc.sendInputEvent({ type: 'mouseUp', x: x1, y, button: 'left', clickCount: 1 });
      c.close();
    }, after - 8000);
    setTimeout(async () => {
      const img = await win.webContents.capturePage();
      (await import('node:fs')).writeFileSync(process.env.SHOT, img.toPNG());
      console.log('shot:', process.env.SHOT);
      app.quit();
    }, after);
  }
});

app.on('window-all-closed', () => app.quit());
app.on('will-quit', (e) => {
  if (!emu || emu.child.exitCode != null) return;
  e.preventDefault();
  emu.stop().finally(() => { emu = null; app.quit(); });
});
