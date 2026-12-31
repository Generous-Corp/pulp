// Every demo page in the assembled deploy dir loads and makes sound.
//
// Serves ./public under the real `_headers` and starts each page that mounts the
// shared player in headless Chrome. An instrument is played a note; an effect
// plays its built-in loop. The page's own output analyser must then be non-silent.
// A MIDI effect has no sound of its own and only has to start.
//
// Pages under example-plugins/ and classic-effects/ are built from external
// repositories. With `--external warn` their failures are reported as warnings
// and do not fail the run; the default is to fail.
//
// Usage: node validate-pages.mjs [--external warn|fail] [--browser <path>] [--port N]
// Exit 0 = PASS. Run after assemble-gallery.mjs; needs playwright-core.
import { spawn } from "node:child_process";
import { appendFileSync, existsSync, readdirSync, readFileSync } from "node:fs";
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
const external = arg("--external", "fail");
if (external !== "warn" && external !== "fail") {
  console.error(`--external takes warn or fail, not ${external}`);
  process.exit(2);
}
const isExternal = (path) => /^(example-plugins|classic-effects)\//.test(path);
const PORT = Number(arg("--port", 8795));
const PUBLIC = fileURLToPath(new URL("./public/", import.meta.url));

const pages = readdirSync(PUBLIC, { recursive: true })
  .map(String)
  .filter((p) => p.endsWith("index.html") && readFileSync(PUBLIC + p, "utf8").includes("mountDemo"))
  .sort();

const failures = [], warnings = [];
function report(path, why) {
  const line = `${path}: ${why}`;
  if (path && isExternal(path) && external === "warn") {
    warnings.push(line);
    console.log(`::warning title=External demo page::${line}`);
  } else {
    failures.push(line);
    console.log(`FAIL  ${line}`);
  }
}

const server = spawn(process.execPath,
  [fileURLToPath(new URL("./serve-headers.mjs", import.meta.url)), "--port", String(PORT)],
  { stdio: ["ignore", "pipe", "inherit"] });

let browser;
try {
  // The server prints its address once it listens.
  await new Promise((resolve, reject) => {
    server.stdout.once("data", resolve);
    server.once("exit", (code) => reject(new Error(`the local server exited with ${code}`)));
  });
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
      const mode = await page.evaluate(() => window.__player.state.mode);
      if (mode === "midi-effect") {
        console.log(`  ok  ${path} starts (MIDI effect)`);
        continue;
      }
      await page.waitForFunction(() => window.__player.state.analyser, null, { timeout: 10000 });
      if (mode === "instrument") await page.evaluate(() => window.__player.noteOn(60, 110));
      const heard = await page.waitForFunction(() => {
        const a = window.__player.state.analyser, d = new Float32Array(a.fftSize);
        a.getFloatTimeDomainData(d);
        return d.some((v) => Math.abs(v) > 0.001);
      }, null, { timeout: 10000 }).then(() => true, () => false);
      if (heard) console.log(`  ok  ${path} makes sound (${mode})`);
      else report(path, `${mode} is silent`);
    } catch (e) {
      report(path, e.message.split("\n")[0]);
    } finally {
      await page.close();
    }
  }
} catch (e) {
  report("", e.message);
} finally {
  if (browser) await browser.close();
  server.kill("SIGTERM");
}
// No page of Pulp's own means this run could not have failed on Pulp's code.
if (!pages.some((p) => !isExternal(p))) report("", `no Pulp demo page among ${pages.length} pages`);

if (process.env.GITHUB_STEP_SUMMARY && warnings.length) {
  appendFileSync(process.env.GITHUB_STEP_SUMMARY,
    `### External demo pages that failed (not blocking here)\n\n${warnings.map((w) => `- ${w}`).join("\n")}\n\n` +
    "A publishing run fails on these and leaves the live site as it is.\n");
}
console.log(failures.length ? `\nFAIL: ${failures.length} page(s)` :
  `\nPASS: ${pages.length - warnings.length} of ${pages.length} demo pages` +
  (warnings.length ? `, ${warnings.length} external page(s) failed` : ""));
process.exit(failures.length ? 1 : 0);
