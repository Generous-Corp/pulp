// Headless validation of the WAMv2 browser fixture.
//
// Serves the assembled fixture and drives index.html in headless Chrome/Chromium
// via playwright-core (pointing at a system/CI browser — no browser download).
// The page loads the WAM through the full AudioWorklet path, renders into an
// OfflineAudioContext, builds its generated GUI, and records the outcome in
// `window.__result` ({ steps:[{name,pass,detail}], pass }). This asserts every
// step passed, so the browser proof runs in CI instead of only by hand.
//
// Prerequisites (the CI lane / README does these): build PulpGainWorklet-wam and
// copy the served files (wam-dsp.js, wam-processor.js, wam-runtime.mjs,
// wam-plugin.js) next to index.html.
//
// Usage: node validate.mjs [--browser <path>] [--screenshot <png>] [--headed]
// Exit 0 = PASS.
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";
import { once } from "node:events";
import { spawn } from "node:child_process";
import { setTimeout as sleep } from "node:timers/promises";
import { existsSync } from "node:fs";
import { chromium } from "playwright-core";

function arg(flag, dflt) {
  const i = process.argv.indexOf(flag);
  return i >= 0 && i + 1 < process.argv.length ? process.argv[i + 1] : dflt;
}
const screenshot = arg("--screenshot", null);
const headed = process.argv.includes("--headed");
const PORT = 8731;
const PAGE = `http://localhost:${PORT}/`;

const CANDIDATES = [
  arg("--browser", null),
  process.env.PLAYWRIGHT_CHROMIUM_PATH,
  process.env.CHROME_PATH,
  "/Applications/Google Chrome Canary.app/Contents/MacOS/Google Chrome Canary",
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
  "/usr/bin/google-chrome",
  "/usr/bin/chromium-browser",
  "/usr/bin/chromium",
].filter(Boolean);

const fail = (m) => { console.error("FAIL: " + m); process.exitCode = 1; };

const here = new URL(".", import.meta.url).pathname;
const executable = () => {
  const path = CANDIDATES.find((candidate) => existsSync(candidate));
  if (!path) throw new Error("no Chrome/Chromium binary found (set CHROME_PATH or --browser)");
  return path;
};

function timing(samples) {
  const sorted = [...samples].sort((a, b) => a - b);
  const percentile = (p) => sorted[Math.ceil(p * sorted.length) - 1];
  return { p50: percentile(0.5), p95: percentile(0.95), samples: sorted.length };
}

async function rasterBenchmark(scalarDir, simdDir) {
  const assets = new Map();
  for (const [variant, dir] of [["scalar", scalarDir], ["simd", simdDir]]) {
    for (const ext of ["js", "wasm", "data"]) {
      const name = `PulpRasterBenchmark.${ext}`;
      assets.set(`/${variant}/${name}`, await readFile(resolve(dir, name)));
    }
  }
  assert.ok(!assets.get("/scalar/PulpRasterBenchmark.wasm")
    .equals(assets.get("/simd/PulpRasterBenchmark.wasm")), "scalar and SIMD Wasm are identical");
  for (const name of ["pulp-ui.js", "ir-source.js"]) {
    assets.set(`/${name}`, await readFile(new URL(`../../super-convolver-ui/${name}`, import.meta.url)));
  }
  assets.set("/", Buffer.from("<!doctype html><title>Pulp raster benchmark</title>"));

  const mime = new Map([["js", "text/javascript"], ["wasm", "application/wasm"]]);
  const server = createServer((req, res) => {
    const bytes = assets.get(req.url);
    if (!bytes) return res.writeHead(404).end();
    res.writeHead(200, {
      "Content-Type": req.url === "/" ? "text/html" : mime.get(req.url.split(".").pop()) ?? "application/octet-stream",
      "Cache-Control": "no-store",
    }).end(bytes);
  });
  server.listen(0, "127.0.0.1");
  let browser;
  try {
    await once(server, "listening");
    browser = await chromium.launch({ executablePath: executable(), headless: !headed });
    const run = async (variant, disableSimd = false) => {
      const page = await browser.newPage();
      const variantsRequested = new Set();
      page.on("request", (request) => {
        const [, build] = new URL(request.url()).pathname.split("/");
        if (build === "scalar" || build === "simd") variantsRequested.add(build);
      });
      try {
        await page.goto(`http://127.0.0.1:${server.address().port}/`);
        const result = await page.evaluate(async ({ variant, disableSimd }) => {
          const { selectPulpUiModule } = await import("/pulp-ui.js");
          const scalar = "/scalar/PulpRasterBenchmark.js";
          const simd = "/simd/PulpRasterBenchmark.js";
          const validate = WebAssembly.validate;
          if (disableSimd) WebAssembly.validate = () => false;
          let entry;
          try {
            entry = selectPulpUiModule(scalar, variant === "simd" ? simd : undefined);
          } finally {
            WebAssembly.validate = validate;
          }

          const start = performance.now();
          const url = new URL(entry, location.href);
          const module = await (await import(url)).default({
            locateFile: (name) => new URL(name, url).href,
          });
          const draw = (frame) => {
            const ptr = module._pulp_raster_benchmark_frame(frame);
            if (!ptr) throw new Error("raster frame returned no pixels");
            return module.HEAPU8.subarray(ptr, ptr + 768 * 480 * 4);
          };
          const first = draw(0);
          const startupMs = performance.now() - start;
          const background = first.slice(0, 4);
          const blurEdge = first.slice((14 * 768 + 128) * 4, (14 * 768 + 128) * 4 + 4);
          if (background.every((value, i) => value === blurEdge[i]) ||
              !first.some((value, i) => i % 4 === 0 && value > 180)) {
            throw new Error("raster fixture must paint both the blur edge and light glyphs");
          }

          for (let frame = 0; frame < 12; ++frame) draw(frame);
          const frameMs = [];
          for (let frame = 0; frame < (disableSimd ? 0 : 60); ++frame) {
            await new Promise(requestAnimationFrame);
            const frameStart = performance.now();
            draw(frame);
            frameMs.push(performance.now() - frameStart);
          }
          const hashes = [];
          for (const frame of [0, 1, 2]) {
            const digest = await crypto.subtle.digest("SHA-256", draw(frame));
            hashes.push(Array.from(new Uint8Array(digest), (byte) => byte.toString(16).padStart(2, "0")).join(""));
          }
          return { startupMs, frameMs, hashes };
        }, { variant, disableSimd });
        assert.deepEqual([...variantsRequested], [disableSimd ? "scalar" : variant]);
        return result;
      } finally {
        await page.close();
      }
    };

    const trials = { scalar: [], simd: [] };
    for (let trial = 0; trial < 6; ++trial) {
      for (const variant of trial % 2 ? ["simd", "scalar"] : ["scalar", "simd"]) {
        trials[variant].push(await run(variant));
      }
    }
    const fallback = await run("simd", true);
    const expected = trials.scalar[0].hashes;
    const parity = Object.values(trials).flat()
      .every(({ hashes }) => hashes.every((hash, i) => hash === expected[i]));
    console.log(JSON.stringify({
      browser: browser.version(),
      pixelParity: parity,
      hashes: Object.fromEntries(Object.entries(trials).map(([key, runs]) => [key, runs.map((run) => run.hashes)])),
      scalarFallback: fallback.hashes.every((hash, i) => hash === expected[i]),
      milliseconds: Object.fromEntries(Object.entries(trials).map(([key, runs]) => [key, {
        startup: timing(runs.map((run) => run.startupMs)),
        frame: timing(runs.flatMap((run) => run.frameMs)),
      }])),
    }, null, 2));
    assert.equal(new Set(expected).size, expected.length, "negative control: different frames must differ");
    assert.deepEqual(fallback.hashes, expected, "scalar fallback pixels differ");
    assert.ok(parity, "scalar and SIMD pixels differ");
  } finally {
    await browser?.close();
    server.close();
  }
}

if (process.argv.includes("--scalar-dir") || process.argv.includes("--simd-dir")) {
  const scalarDir = arg("--scalar-dir", null);
  const simdDir = arg("--simd-dir", null);
  assert.ok(scalarDir && simdDir, "--scalar-dir and --simd-dir are both required");
  await rasterBenchmark(scalarDir, simdDir);
} else {
  if (!existsSync(here + "wam-dsp.js") || !existsSync(here + "wam-plugin.js")) {
    fail("fixture not assembled — build PulpGainWorklet-wam and copy wam-dsp.js / wam-*.js next to index.html (see README).");
    process.exit(1);
  }

  const server = spawn(process.execPath, [here + "serve.mjs"], { stdio: ["ignore", "pipe", "inherit"] });
  await sleep(400);

  let browser;
  try {
    const exe = CANDIDATES.find((p) => existsSync(p));
    if (!exe) { fail("no Chrome/Chromium binary found (set CHROME_PATH or --browser)"); }
    else {
      browser = await chromium.launch({ executablePath: exe, headless: !headed });
      const page = await browser.newPage();
      page.on("console", (m) => console.log("  [page]", m.text()));
      page.on("pageerror", (e) => console.log("  [pageerror]", e.message));
      await page.goto(PAGE, { waitUntil: "load" });

      await page.waitForFunction(() => window.__result && (window.__result.pass || window.__result.error || window.__result.steps.length >= 4),
        null, { timeout: 30000 });
      const result = await page.evaluate(() => window.__result);
      for (const s of result.steps) console.log(`  ${s.pass ? "ok  " : "FAIL"} ${s.name}${s.detail ? " — " + s.detail : ""}`);
      if (result.error) console.log("  error:", result.error);
      if (screenshot) { await page.screenshot({ path: screenshot }); console.log("screenshot:", screenshot); }

      if (!result.pass) throw new Error("one or more browser checks failed");
      console.log("PASS: WAMv2 plugin loaded and rendered in the browser (all checks passed)");
    }
  } catch (e) {
    fail(String(e && e.message ? e.message : e));
  } finally {
    if (browser) await browser.close();
    server.kill("SIGTERM");
  }
}
