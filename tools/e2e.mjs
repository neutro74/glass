// Connects the page to a running glassd and reports what it shows.
// GLASS_KEY=... node tools/e2e.mjs [auto|webrtc|ws]   (serve the page first: npm run serve)
import { chromium, firefox } from 'playwright-core';
import { existsSync, readdirSync, mkdirSync } from 'node:fs';
import { join } from 'node:path';
import { homedir } from 'node:os';

function playwrightChromium() {
  const base = join(homedir(), '.cache/ms-playwright');
  const dir = readdirSync(base).filter((d) => /^chromium-\d/.test(d)).sort().pop();
  const p = join(base, dir, 'chrome-linux64/chrome');
  return existsSync(p) ? p : join(base, dir, 'chrome-linux/chrome');
}

const transport = process.argv[2] || 'auto';
const page_url = process.env.PAGE || 'http://127.0.0.1:8724/';
const address = process.env.ADDRESS || '127.0.0.1:8723';
const key = process.env.GLASS_KEY;
const shots = process.env.SHOTS || '/tmp/glass-shots';
mkdirSync(shots, { recursive: true });

const browser = process.env.BROWSER === 'firefox'
  ? await firefox.launch({ headless: true, firefoxUserPrefs: { 'media.autoplay.default': 0 } })
  : await chromium.launch({ executablePath: process.env.CHROME || playwrightChromium(), headless: true, args: ['--autoplay-policy=no-user-gesture-required', ...(process.env.CHROME_ARGS ? process.env.CHROME_ARGS.split(' ') : [])] });
const context = await browser.newContext({ viewport: { width: 1440, height: 900 } });
await context.addInitScript((t) => localStorage.setItem('glass.settings', JSON.stringify({ transport: t, hud: 'full' })), transport);
const page = await context.newPage();
page.on('console', (m) => console.log(`[console.${m.type()}]`, m.text().slice(0, 300)));
page.on('pageerror', (e) => console.log('[pageerror]', e.message));

await page.goto(`${page_url}#a=${encodeURIComponent(address)}&k=${encodeURIComponent(key)}`);
await page.waitForSelector('#stream:not(.hidden)', { timeout: 15000 });
await page.waitForTimeout(7000);

// VIEW_ONLY=1 for a real desktop: read the stats and leave its mouse and keyboard alone.
if (process.env.VIEW_ONLY) {
  await page.waitForTimeout(3000);
  console.log(await page.evaluate(() => document.querySelector('#hud').textContent));
  await browser.close();
  process.exit(0);
}

// Move the remote pointer and click, to exercise input.
await page.mouse.move(700, 450);
await page.mouse.move(720, 470);
await page.mouse.click(720, 470);
await page.keyboard.press('a');
await page.keyboard.press('Shift+B');
await page.mouse.wheel(0, 120);
await page.mouse.click(720, 470, { button: 'right' });
await page.waitForTimeout(1500);

const result = await page.evaluate(() => ({
  bar: document.querySelector('#bar-stats').textContent,
  hud: document.querySelector('#hud').textContent,
  video: { w: document.querySelector('#video').videoWidth, h: document.querySelector('#video').videoHeight },
  canvas: { w: document.querySelector('#canvas').width, h: document.querySelector('#canvas').height },
}));
console.log(JSON.stringify(result, null, 2));
await page.screenshot({ path: `${shots}/stream-${transport}.png` });

await page.keyboard.press('Control+Alt+Shift+M');
await page.waitForTimeout(500);
await page.screenshot({ path: `${shots}/panel-${transport}.png` });
await page.click('.tab:nth-child(4)');
await page.waitForTimeout(1500);
await page.screenshot({ path: `${shots}/info-${transport}.png` });
await browser.close();
