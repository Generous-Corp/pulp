// Every instrument page in the assembled deploy dir makes sound.
//
// Serves ./public under the real `_headers`, starts each demo page in headless
// Chrome, and for each plugin that describes itself as an instrument plays a note
// and reads the page's own output analyser. A page that loads, shows its UI and
// stays silent fails here, so it is not published.
//
// Usage: node validate-instruments.mjs [--browser <path>] [--port N]
// Exit 0 = PASS. Run after assemble-gallery.mjs; needs playwright-core.
import { spawn } from "node:child_process";
import { setTimeout as sleep } from "node:timers/promises";
import { existsSync, readdirSync, readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright-core";

function arg(flag, dflt) {
  const i = process.argv.indexOf(flag);
  return i >= 0 && i + 1 < process.argv.length ? process.argv[i + 1] : dflt;
}
const browserPath = [
  arg("--browser", null), process.env.PLAYWRIGHT_CHROMIUM_PATH, process.env.CHROME_PATH,
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  "/Applications/Chromium.app/Contents/MacOS/Chromium",
  "/usr/bin/google-chrome", "/usr/bin/chromium",
].filter(Boolean).find((p) => existsSync(p));
const PORT = Number(arg("--port", 8795));
const PUBLIC = fileURLToPath(new URL("./public/", import.meta.url));

// Gallery demo pages are the ones that mount the shared player with a __start hook.
const pages = readdirSync(PUBLIC, { recursive: true })
  .map(String)
  .filter((p) => p.endsWith("index.html") && readFileSync(PUBLIC + p, "utf8").includes("mountDemo"))
  .sort();

const server = spawn(process.execPath,
  [fileURLToPath(new URL("./serve-headers.mjs", import.meta.url)), "--port", String(PORT)],
  { stdio: ["ignore", "pipe", "inherit"] });
await sleep(500);

let browser, instruments = 0, failed = 0;
try {
  if (!browserPath) throw new Error("no Chrome/Chromium binary found (pass --browser)");
  browser = await chromium.launch({ executablePath: browserPath, headless: true,
    args: ["--autoplay-policy=no-user-gesture-required"] });
  for (const path of pages) {
    const page = await browser.newPage();
    try {
      await page.goto(`http://localhost:${PORT}/${path}`, { waitUntil: "load" });
      await page.waitForFunction(() => window.__start, null, { timeout: 20000 });
      await page.evaluate(() => { window.__start(); });
      await page.waitForFunction(() => window.__demo?.started && window.__demo?.descriptor, null, { timeout: 30000 });
      if (!(await page.evaluate(() => window.__demo.descriptor.isInstrument))) continue;
      instruments++;
      await page.waitForFunction(() => window.__player.state.analyser, null, { timeout: 10000 });
      await page.evaluate(() => window.__player.noteOn(60, 110));
      await page.waitForFunction(() => {
        const a = window.__player.state.analyser, d = new Float32Array(a.fftSize);
        a.getFloatTimeDomainData(d);
        return d.some((v) => Math.abs(v) > 0.01);
      }, null, { timeout: 5000 }).then(
        () => console.log(`  ok  ${path} makes sound`),
        () => { failed++; console.log(`FAIL  ${path} is an instrument and is silent after a note`); });
    } catch (e) {
      failed++;
      console.log(`FAIL  ${path}: ${e.message.split("\n")[0]}`);
    } finally {
      await page.close();
    }
  }
} catch (e) {
  failed++;
  console.log("FAIL  " + e.message);
} finally {
  if (browser) await browser.close();
  server.kill("SIGTERM");
}
// Finding no instrument means this check looked at nothing.
if (!instruments) { failed++; console.log(`FAIL  no instrument page among ${pages.length} demo pages`); }
console.log(failed ? "\nFAIL" : `\nPASS: ${instruments} instrument page(s) of ${pages.length} make sound`);
process.exit(failed ? 1 : 0);
