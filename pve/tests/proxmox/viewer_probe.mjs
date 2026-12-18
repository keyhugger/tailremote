// Field probe for the Proxmox test cases: opens the real web viewer served by tailremote-pve,
// waits for video, and reports what the browser actually received.
//
//   node viewer_probe.mjs <viewer-url-with-token> [options]
//     --display <id>     open this VM (e.g. vm-251) instead of the viewer's default
//     --seconds <n>      measurement window (default 10)
//     --audio            also measure the received audio (level and dominant frequency)
//     --shot <file.png>  save a screenshot of the decoded video at the end
//     --headed           show the browser window (needs a desktop session)
//     --hold <n>         keep the session open n more seconds after measuring (for manual checks)
//
// Prints one JSON object. Needs Node 18+ and Playwright with Chromium:
//   npm install playwright && npx playwright install chromium
// Headless Chromium only decodes Baseline H.264, so the host may send a smaller stream than to a
// desktop browser; `video` shows the size actually decoded.
import { createRequire } from 'node:module';
import { writeFileSync } from 'node:fs';

const require = createRequire(import.meta.url);
const { chromium } = require('playwright');

const [url, ...rest] = process.argv.slice(2);
const opt = (name, dflt) => {
  const i = rest.indexOf(name);
  return i >= 0 ? rest[i + 1] : dflt;
};
const flag = (name) => rest.includes(name);
if (!url) {
  console.error('usage: node viewer_probe.mjs <url-with-token> [--display id] [--seconds n] [--audio] [--shot f.png] [--headed] [--hold n]');
  process.exit(2);
}
const seconds = Number(opt('--seconds', '10'));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const target = new URL(url);
const display = opt('--display');
if (display) target.pathname = '/display/' + encodeURIComponent(display);

const browser = await chromium.launch({
  headless: !flag('--headed'),
  args: ['--autoplay-policy=no-user-gesture-required'],
});
const result = { url: target.origin + target.pathname, display: display || '(default)' };
try {
  const page = await browser.newPage({ viewport: { width: 1600, height: 1000 } });
  const t0 = Date.now();
  await page.goto(target.toString());
  await page.waitForFunction(() => {
    const v = document.querySelector('video');
    return v && v.videoWidth > 0 && !v.paused;
  }, null, { timeout: 30000, polling: 100 });
  result.firstFrameMs = Date.now() - t0;
  await sleep(1500);

  const status = () => page.evaluate(async () => (await fetch('/api/status', { cache: 'no-store' })).json());
  const session = (st) => (st.sessions || []).find((s) => s.connectionState === 'connected') || (st.sessions || [])[0] || {};
  const before = session(await status());

  const presented = await page.evaluate((ms) => new Promise((resolve) => {
    const v = document.querySelector('video');
    let n = 0;
    const start = performance.now();
    const tick = () => {
      n++;
      if (performance.now() - start < ms) v.requestVideoFrameCallback(tick);
      else resolve(n);
    };
    v.requestVideoFrameCallback(tick);
  }), seconds * 1000);

  const st = await status();
  const after = session(st);
  result.video = await page.evaluate(() => {
    const v = document.querySelector('video');
    return { width: v.videoWidth, height: v.videoHeight };
  });
  result.browserPresentedFps = +(presented / seconds).toFixed(1);
  result.agentEncodedFps = before.framesEncoded !== undefined
    ? +(((after.framesEncoded || 0) - before.framesEncoded) / seconds).toFixed(1) : null;
  result.session = {
    fps: after.fps, encoder: after.encoder, width: after.width, height: after.height,
    capture: after.capture, connectionState: after.connectionState,
  };
  // A display without a `modes` list can be resized ("Match my screen").
  result.displays = (st.displays || []).map((d) => ({
    id: d.id, name: d.name, width: d.pixelWidth ?? d.width, height: d.pixelHeight ?? d.height,
    refreshRate: d.refreshRate, resizable: !('modes' in d),
  }));
  if (st.lastSessionError) result.lastSessionError = st.lastSessionError;

  if (flag('--audio')) {
    result.audio = await page.evaluate((ms) => new Promise((resolve) => {
      const v = document.querySelector('video');
      const track = v?.srcObject?.getAudioTracks?.()[0];
      if (!track) return resolve({ error: 'no audio track in the stream' });
      const ctx = new AudioContext();
      const src = ctx.createMediaStreamSource(new MediaStream([track]));
      const an = ctx.createAnalyser();
      an.fftSize = 8192;
      src.connect(an);
      const bins = new Float32Array(an.frequencyBinCount);
      const time = new Float32Array(an.fftSize);
      let best = { db: -Infinity, hz: 0 }, rms = 0, n = 0;
      const iv = setInterval(() => {
        an.getFloatFrequencyData(bins);
        an.getFloatTimeDomainData(time);
        let s = 0;
        for (const x of time) s += x * x;
        rms = Math.max(rms, Math.sqrt(s / time.length));
        for (let i = 1; i < bins.length; i++) {
          if (bins[i] > best.db) best = { db: bins[i], hz: (i * ctx.sampleRate) / an.fftSize };
        }
        n++;
      }, 50);
      setTimeout(() => {
        clearInterval(iv);
        ctx.close();
        resolve({ rms: +rms.toFixed(3), dominantHz: Math.round(best.hz), peakDb: Math.round(best.db), samples: n });
      }, ms);
    }), Math.min(seconds, 5) * 1000);
  }

  const shot = opt('--shot');
  if (shot) {
    const png = await page.evaluate(() => {
      const v = document.querySelector('video');
      const c = document.createElement('canvas');
      c.width = v.videoWidth;
      c.height = v.videoHeight;
      c.getContext('2d').drawImage(v, 0, 0);
      return c.toDataURL('image/png').split(',')[1];
    });
    writeFileSync(shot, Buffer.from(png, 'base64'));
    result.screenshot = shot;
  }
  const hold = Number(opt('--hold', '0'));
  if (hold > 0) await sleep(hold * 1000);
} catch (e) {
  result.error = String(e && e.message ? e.message : e);
  process.exitCode = 1;
} finally {
  await browser.close();
}
console.log(JSON.stringify(result, null, 2));
