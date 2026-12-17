// End-to-end: real web viewer (web/) in Chromium -> tailremote-pve -> QEMU VNC.
//
// Usage: node viewer_e2e.mjs <scenario> <viewer-url-with-token> <out-dir> [options]
//   bios   SeaBIOS guest: video decodes at 720x400, Esc opens the boot menu.
//   linux  Linux/busybox guest with its shell on tty1 and serial on a file:
//            --serial <file>  types a command whose output goes to the serial log, checks the
//                             exact text arrived (keymap + Shift handling);
//            --qmp <socket>   resets the VM mid-session and checks the viewer follows the
//                             resolution change (1024x768 -> 720x400 BIOS -> back).
//            --expect <WxH|any>  initial guest size (default 1024x768).
//            --anim <seconds> runs the guest's DRM animator (fbanim, 60 Hz with dirty-rect
//                             flushes) and reports guest, agent and browser frame rates;
//            --min-fps <n>    fails when the browser presented fewer than n fps during it.
//            --audio          the guest plays 440 Hz (guest `tone`); the browser must receive it
//                             (Web Audio FFT on the received stream).
//            --clipboard      browser -> VM (Ctrl+V) and VM -> browser text via the guest's vdagent
//                             (guest `vdfake`).
//            --resize <WxH>   asks the host to resize the guest (what the viewer's "Match size"
//                             does; needs the D-Bus display + virtio-gpu) and checks the stream
//                             follows. The aspect ratio is compared: headless Chromium only
//                             offers Baseline H.264, so large sizes are legitimately downscaled.
//          Also measures presented fps in the browser while the guest scrolls text.
import { createRequire } from 'node:module';
import { mkdirSync, readFileSync } from 'node:fs';
import net from 'node:net';

const require = createRequire(import.meta.url);
const { chromium } = require('playwright');

const [scenario, url, outDir = '.', ...rest] = process.argv.slice(2);
const opt = (name) => {
  const i = rest.indexOf(name);
  return i >= 0 ? rest[i + 1] : undefined;
};
if (!scenario || !url) {
  console.error('usage: node viewer_e2e.mjs <bios|linux> <url> [out-dir] [--serial f] [--qmp s]');
  process.exit(2);
}
mkdirSync(outDir, { recursive: true });

const fail = (msg) => {
  console.error('FAIL: ' + msg);
  process.exitCode = 1;
};
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Fraction of bright pixels in the decoded video, plus a coarse 16x9 luminance signature.
const sampleVideo = () => {
  const v = document.querySelector('video');
  if (!v || !v.videoWidth) return null;
  const c = document.createElement('canvas');
  c.width = v.videoWidth;
  c.height = v.videoHeight;
  const ctx = c.getContext('2d');
  ctx.drawImage(v, 0, 0);
  const d = ctx.getImageData(0, 0, c.width, c.height).data;
  let bright = 0;
  const sig = new Array(16 * 9).fill(0);
  for (let y = 0; y < c.height; y++) {
    for (let x = 0; x < c.width; x++) {
      const i = (y * c.width + x) * 4;
      const l = (d[i] + d[i + 1] + d[i + 2]) / 3;
      if (l > 128) bright++;
      sig[Math.floor((y * 9) / c.height) * 16 + Math.floor((x * 16) / c.width)] += l;
    }
  }
  return { w: c.width, h: c.height, bright: bright / (c.width * c.height), sig };
};
const regionsChanged = (a, b) =>
  a.sig.reduce((n, v, j) => n + (Math.abs(v - b.sig[j]) > b.sig[j] * 0.05 + 500 ? 1 : 0), 0);

// Count frames actually presented by the <video> element over a window.
const countPresented = (ms) => new Promise((resolve) => {
  const v = document.querySelector('video');
  let n = 0;
  const t0 = performance.now();
  const tick = () => {
    n++;
    if (performance.now() - t0 < ms) v.requestVideoFrameCallback(tick);
    else resolve(n);
  };
  v.requestVideoFrameCallback(tick);
  setTimeout(() => resolve(n), ms + 1000);
});

const qmp = (path, command) => new Promise((resolve, reject) => {
  const s = net.createConnection(path);
  let buf = '';
  let stage = 0;
  s.on('data', (d) => {
    buf += d.toString();
    let nl;
    while ((nl = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, nl);
      buf = buf.slice(nl + 1);
      if (line.includes('"event"')) continue;
      if (stage === 0) { stage = 1; s.write('{"execute":"qmp_capabilities"}\n'); }
      else if (stage === 1) { stage = 2; s.write(JSON.stringify({ execute: command }) + '\n'); }
      else { s.end(); resolve(line); }
    }
  });
  s.on('error', reject);
});

// US layout: shifted character -> unshifted key Playwright can press.
const SHIFTED = { '!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8', '(': '9',
  ')': '0', '_': '-', '+': '=', '{': '[', '}': ']', '|': '\\', ':': ';', '"': "'", '<': ',', '>': '.',
  '?': '/', '~': '`' };
const baseKey = (ch) => SHIFTED[ch] ?? (/[A-Z]/.test(ch) ? ch.toLowerCase() : null);

// Like a physical keyboard: Shift is its own keydown/keyup around shifted characters.
// (Playwright's keyboard.type() sends '$' as Digit4 with no Shift at all.)
const typeWithShiftKey = async (page, text) => {
  for (const ch of text) {
    const base = baseKey(ch);
    if (base) {
      await page.keyboard.down('Shift');
      await page.keyboard.press(base === ' ' ? 'Space' : base);
      await page.keyboard.up('Shift');
    } else {
      await page.keyboard.press(ch === ' ' ? 'Space' : ch);
    }
  }
};

// Like a touch keyboard: shifted characters carry only the Shift modifier flag, with no
// ShiftLeft key event, so the host must synthesize the modifier from the mask.
const KEYCODE = (ch) => {
  if (/[a-z0-9]/i.test(ch)) return { code: /[0-9]/.test(ch) ? 'Digit' + ch : 'Key' + ch.toUpperCase(), vk: ch.toUpperCase().charCodeAt(0) };
  const map = { ' ': ['Space', 32], '-': ['Minus', 189], '=': ['Equal', 187], '[': ['BracketLeft', 219],
    ']': ['BracketRight', 221], '\\': ['Backslash', 220], ';': ['Semicolon', 186], "'": ['Quote', 222],
    ',': ['Comma', 188], '.': ['Period', 190], '/': ['Slash', 191], '`': ['Backquote', 192] };
  const m = map[ch];
  return m ? { code: m[0], vk: m[1] } : null;
};
const typeWithModifierFlagOnly = async (cdp, text) => {
  for (const ch of text) {
    const base = baseKey(ch) ?? ch;
    const k = KEYCODE(base);
    if (!k) throw new Error('no key for ' + ch);
    const modifiers = baseKey(ch) ? 8 : 0; // CDP: 8 = Shift
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyDown', modifiers, key: ch, code: k.code, windowsVirtualKeyCode: k.vk, text: ch });
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyUp', modifiers, key: ch, code: k.code, windowsVirtualKeyCode: k.vk });
  }
};

const waitSerial = async (serial, needle) => {
  for (let i = 0; i < 40; i++) {
    if (readFileSync(serial, 'utf8').includes(needle)) return true;
    await sleep(250);
  }
  return false;
};

const sessionStats = async (page) => {
  const st = await page.evaluate(async () => (await fetch('/api/status', { cache: 'no-store' })).json());
  return (st.sessions || []).find((s) => s.connectionState === 'connected') || (st.sessions || [])[0] || {};
};

const waitVideo = (page, pred, timeout = 30000) =>
  page.waitForFunction(pred, null, { timeout, polling: 100 });

// Dominant frequency and level of the received audio track, measured in the page.
const measureAudio = (ms) => new Promise((resolve) => {
  const v = document.querySelector('video');
  const track = v?.srcObject?.getAudioTracks?.()[0];
  if (!track) return resolve({ error: 'no audio track' });
  const ctx = new AudioContext();
  const src = ctx.createMediaStreamSource(new MediaStream([track]));
  const an = ctx.createAnalyser();
  an.fftSize = 8192;
  src.connect(an);
  const bins = new Float32Array(an.frequencyBinCount);
  const time = new Float32Array(an.fftSize);
  let best = { db: -Infinity, hz: 0 }, rms = 0, n = 0;
  const t0 = performance.now();
  const tick = () => {
    an.getFloatFrequencyData(bins);
    an.getFloatTimeDomainData(time);
    let ss = 0;
    for (const x of time) ss += x * x;
    rms = Math.max(rms, Math.sqrt(ss / time.length));
    for (let i = 1; i < bins.length; i++) {
      if (bins[i] > best.db) best = { db: bins[i], hz: (i * ctx.sampleRate) / an.fftSize };
    }
    n++;
    if (performance.now() - t0 < ms) setTimeout(tick, 50);
    else { ctx.close(); resolve({ hz: Math.round(best.hz), db: Math.round(best.db), rms: Number(rms.toFixed(3)), n }); }
  };
  ctx.resume().then(tick);
});

const browser = await chromium.launch({ args: ['--autoplay-policy=no-user-gesture-required'] });
try {
  const page = await browser.newPage({
    viewport: { width: 1280, height: 900 },
    permissions: ['clipboard-read', 'clipboard-write'],
  });
  page.on('console', (m) => { if (m.type() === 'error') console.log('[page]', m.text()); });
  page.on('response', async (res) => {
    if (!res.url().includes('/api/clipboard')) return;
    const req = res.request();
    console.log(`[clipboard] ${req.method()} -> ${res.status()} session-header=${Boolean(req.headers()['x-tailremote-session'])}` +
      (res.status() >= 400 ? ` ${(await res.text().catch(() => '')).slice(0, 160)}` : ''));
  });
  const t0 = Date.now();
  await page.goto(url);
  await waitVideo(page, () => {
    const v = document.querySelector('video');
    return v && v.videoWidth > 0 && v.readyState >= 2;
  });
  console.log(`first frame after ${Date.now() - t0} ms`);
  await sleep(800);
  const before = await page.evaluate(sampleVideo);
  console.log(`video ${before.w}x${before.h}, bright=${before.bright.toFixed(4)}`);
  if (before.bright < 0.002) fail('video looks blank');
  await page.screenshot({ path: `${outDir}/${scenario}-initial.png` });
  const box = await page.locator('video').boundingBox();
  await page.mouse.click(box.x + box.width / 2, box.y + box.height / 2); // focus the stage

  if (scenario === 'bios') {
    if (before.w !== 720 || before.h !== 400) fail(`expected 720x400, got ${before.w}x${before.h}`);
    await page.keyboard.press('Escape');
    let changed = 0;
    for (let i = 0; i < 20 && changed < 3; i++) {
      await sleep(250);
      changed = regionsChanged(await page.evaluate(sampleVideo), before);
    }
    console.log(`after Esc: ${changed}/144 screen regions changed`);
    if (changed < 3) fail('keyboard input did not change the guest screen');
    await page.screenshot({ path: `${outDir}/bios-after-esc.png` });
  } else if (scenario === 'linux') {
    const expect = opt('--expect') || '1024x768';
    if (expect !== 'any' && `${before.w}x${before.h}` !== expect) fail(`expected ${expect}, got ${before.w}x${before.h}`);
    const serial = opt('--serial');
    if (serial) {
      // Shifted symbols ($ ( * ) > ") exercise modifier handling; the guest computes the numbers.
      const m1 = 'kbd-' + Date.now().toString(36);
      await typeWithShiftKey(page, `echo "${m1}-$((6*7))" > /dev/ttyS0`);
      await page.keyboard.press('Enter');
      const ok1 = await waitSerial(serial, `${m1}-42`);
      console.log(`physical-keyboard typing reached the guest: ${ok1 ? 'yes' : 'NO'} (${m1}-42)`);
      if (!ok1) fail('typed command (Shift key events) not found on the guest serial port');

      const cdp = await page.context().newCDPSession(page);
      const m2 = 'touch-' + Date.now().toString(36);
      await typeWithModifierFlagOnly(cdp, `echo "${m2}-$((2*3))" > /dev/ttyS0`);
      await page.keyboard.press('Enter');
      const ok2 = await waitSerial(serial, `${m2}-6`);
      console.log(`modifier-flag-only typing reached the guest: ${ok2 ? 'yes' : 'NO'} (${m2}-6)`);
      if (!ok2) fail('typed command (modifier flags only) not found on the guest serial port');
    }

    if (rest.includes('--clipboard') && serial) {
      // Runs before anything presses Ctrl+C: the viewer treats Ctrl+C as "the remote copied"
      // and then (by design) won't overwrite the remote clipboard on the next Ctrl+V.
      // Browser -> VM: the guest agent waits for an offer; Ctrl+V in the viewer pushes the
      // browser's clipboard to the VM first (viewer protocol), the guest then pastes it.
      const toVm = 'from-browser-' + Date.now().toString(36);
      await typeWithShiftKey(page, 'vdfake paste 20 > /dev/ttyS0 &');
      await page.keyboard.press('Enter');
      await sleep(800);
      await page.evaluate((t) => navigator.clipboard.writeText(t), toVm);
      await page.keyboard.press('Control+V');
      const okIn = await waitSerial(serial, `vdfake-paste:${toVm}`);
      console.log(`clipboard browser -> VM: ${okIn ? 'yes' : 'NO'} (${toVm})`);
      if (!okIn) fail('browser clipboard did not reach the guest');

      // VM -> browser: the guest copies; the viewer must end up with it in its clipboard.
      const fromVm = 'from-guest-' + Date.now().toString(36);
      await page.keyboard.press('Enter');
      await typeWithShiftKey(page, `vdfake copy ${fromVm} 10 > /dev/ttyS0 &`);
      await page.keyboard.press('Enter');
      let got = '';
      for (let i = 0; i < 40 && got !== fromVm; i++) {
        await sleep(250);
        got = await page.evaluate(() => navigator.clipboard.readText().catch((e) => 'ERR ' + e.message));
      }
      console.log(`clipboard VM -> browser: ${got === fromVm ? 'yes' : 'NO'} (${got})`);
      if (got !== fromVm) fail('guest clipboard did not reach the browser');
    }

    // Sustained motion: the guest scrolls text for a while; measure browser + agent side.
    await typeWithShiftKey(page, 'i=0; while [ $i -lt 4000 ]; do echo "scroll $i $(cat /proc/uptime)"; i=$((i+1)); done');
    await page.keyboard.press('Enter');
    await sleep(1500);
    const s0 = await sessionStats(page);
    const tA = Date.now();
    const presented = await page.evaluate(countPresented, 5000);
    const s1 = await sessionStats(page);
    const secs = (Date.now() - tA) / 1000;
    const encFps = ((s1.framesEncoded || 0) - (s0.framesEncoded || 0)) / secs;
    console.log(`motion: browser presented ${(presented / 5).toFixed(1)} fps, agent encoded ${encFps.toFixed(1)} fps ` +
      `(${s1.encoder}, ${s1.width}x${s1.height}, session fps=${s1.fps}, capture=${s1.capture})`);
    if (presented < 25) fail('too few frames presented during motion');
    await page.screenshot({ path: `${outDir}/linux-scrolling.png` });

    const anim = Number(opt('--anim') || 0);
    if (anim > 0 && serial) {
      await page.keyboard.press('Control+C');
      const before = readFileSync(serial, 'utf8').length;
      await typeWithShiftKey(page, `fbanim ${anim} 60 > /dev/ttyS0`);
      await page.keyboard.press('Enter');
      await sleep(1000);
      const a0 = await sessionStats(page);
      const tA = Date.now();
      const windowMs = Math.max(1000, (anim - 2) * 1000);
      const presented = await page.evaluate(countPresented, windowMs);
      const a1 = await sessionStats(page);
      const secs = (Date.now() - tA) / 1000;
      let guestLine = '';
      for (let i = 0; i < 40 && !guestLine; i++) {
        const m = /fbanim: .*/.exec(readFileSync(serial, 'utf8').slice(before));
        if (m) guestLine = m[0];
        else await sleep(250);
      }
      const enc = ((a1.framesEncoded || 0) - (a0.framesEncoded || 0)) / secs;
      console.log(`animation: guest "${guestLine || 'no report'}"; agent encoded ${enc.toFixed(1)} fps; ` +
        `browser presented ${(presented / (windowMs / 1000)).toFixed(1)} fps (session fps=${a1.fps})`);
      if (!guestLine) fail('guest animator did not report');
      const minFps = Number(opt('--min-fps') || 0);
      if (minFps && presented / (windowMs / 1000) < minFps) fail(`animation below ${minFps} fps in the browser`);
      await page.screenshot({ path: `${outDir}/linux-anim.png` });
    }

    if (rest.includes('--audio') && serial) {
      await page.keyboard.press('Control+C');
      await typeWithShiftKey(page, 'tone 6 440 > /dev/ttyS0 2>&1 &');
      await page.keyboard.press('Enter');
      await sleep(1500);
      const a = await page.evaluate(measureAudio, 3000);
      console.log(`audio in the browser: ${JSON.stringify(a)}`);
      if (a.error || Math.abs(a.hz - 440) > 15 || a.rms < 0.02) fail('440 Hz guest tone not received in the browser');
      await sleep(2500);
    }

    const resize = opt('--resize');
    if (resize) {
      await page.keyboard.press('Control+C');
      const [rw, rh] = resize.split('x').map(Number);
      const id = (await page.evaluate(async () => (await fetch('/api/status')).json())).displays[0].id;
      const res = await page.evaluate(async ([id, w, h]) => {
        const r = await fetch('/api/displays/' + encodeURIComponent(id) + '/mode', {
          method: 'POST', headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ width: w, height: h, hiDPI: false }) });
        return { status: r.status, body: await r.json() };
      }, [id, rw, rh]);
      if (res.status !== 200) fail(`resize request failed: ${res.status} ${JSON.stringify(res.body)}`);
      const want = rw / rh;
      await waitVideo(page, (want) => {
        const v = document.querySelector('video');
        return v.videoWidth > 0 && Math.abs(v.videoWidth / v.videoHeight - want) < 0.02;
      }, 20000).catch(() => {});
      const v = await page.evaluate(sampleVideo);
      const ok = Math.abs(v.w / v.h - want) < 0.02;
      console.log(`resize to ${resize}: stream now ${v.w}x${v.h} (aspect ${(v.w / v.h).toFixed(3)} vs ${want.toFixed(3)}) ${ok ? 'ok' : 'NOT FOLLOWED'}`);
      if (!ok) fail('stream did not follow the guest resize');
      await sleep(1500);
      await page.screenshot({ path: `${outDir}/linux-resized.png` });
    }

    const qmpSock = opt('--qmp');
    if (qmpSock) {
      await page.keyboard.press('Control+C');
      await qmp(qmpSock, 'system_reset');
      await waitVideo(page, () => document.querySelector('video').videoWidth === 720, 20000)
        .then(() => console.log('after reset: viewer switched to 720x400 (BIOS text mode)'))
        .catch(() => fail('viewer did not follow the BIOS resolution after reset'));
      await waitVideo(page, () => document.querySelector('video').videoWidth === 1024, 90000)
        .then(() => console.log('after boot: viewer switched back to 1024x768'))
        .catch(() => fail('viewer did not follow the resolution change back to 1024x768'));
      // The VESA switch happens seconds before init prints anything: wait for the guest to draw.
      const tDraw = Date.now();
      let end = await page.evaluate(sampleVideo);
      while (end.bright < 0.002 && Date.now() - tDraw < 30000) {
        await sleep(250);
        end = await page.evaluate(sampleVideo);
      }
      console.log(`after boot: guest text visible in the stream after ${Date.now() - tDraw} ms (bright=${end.bright.toFixed(4)})`);
      if (end.bright < 0.002) fail('video blank after reboot');
      await page.screenshot({ path: `${outDir}/linux-after-reboot.png` });
    }
  }

  const s = await sessionStats(page);
  console.log(`session ice=${s.iceState} encoder=${s.encoder} capture=${s.capture} size=${s.width}x${s.height} framesEncoded=${s.framesEncoded}`);
  if (!s.framesEncoded) fail('session encoded no frames');
} finally {
  await browser.close();
}
if (!process.exitCode) console.log(`E2E ${scenario}: OK`);
