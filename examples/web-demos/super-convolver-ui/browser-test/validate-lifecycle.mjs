// Exercise the assembled pages, their real worklets and the editor in one browser.
// node validate-lifecycle.mjs <gallery> <wam-build> <wclap-build> [chrome firefox webkit]
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { createServer } from "node:http";
import { extname } from "node:path";
import { chromium, firefox, webkit } from "playwright-core";
import { LOOPBACK_HOST, decodeLocalRequestPath, sendFixedText }
  from "../../tools/local-http-security.mjs";
import { resolveLifecycleInstrument } from "./fixture-assets.mjs";

const [gallery, wamBuild, wclapBuild, ...engines] = process.argv.slice(2);
assert(wclapBuild, "expected gallery, WAM build and WebCLAP build directories");
if (!engines.length) engines.push("chrome", "firefox", "webkit");

// SuperConvolver is an effect. Use the test instruments for note input, in the
// same context and through the same adapter factory as each running effect.
const instruments = new Map([
  ["/notes/wam-dsp.js", resolveLifecycleInstrument("/notes/wam-dsp.js", { gallery, wamBuild, wclapBuild })],
  ["/notes/TestTone.wasm", resolveLifecycleInstrument("/notes/TestTone.wasm", { gallery, wamBuild, wclapBuild })],
  ["/notes/wam-processor.js", resolveLifecycleInstrument("/notes/wam-processor.js", { gallery, wamBuild, wclapBuild })],
  ["/notes/wam-runtime.mjs", resolveLifecycleInstrument("/notes/wam-runtime.mjs", { gallery, wamBuild, wclapBuild })],
]);
for (const [route, file] of instruments) assert(file, "missing " + route);
const mime = { ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript",
  ".wasm": "application/wasm", ".css": "text/css", ".woff2": "font/woff2" };
// Worklet module imports can be invisible to Playwright page response events.
// Each page is run in isolation, so count successful loads at the fixture server.
const assets = new Set();
const server = createServer(async (req, res) => {
  try {
    const url = decodeLocalRequestPath(req.url);
    const file = url && (instruments.get(url.pathname) ??
      resolveCanonicalAsset(gallery, url.segments, { indexFile: "index.html" }));
    if (!file) return sendFixedText(res, 404, "missing");
    const bytes = await readFile(file);
    assets.add(url.pathname);
    res.writeHead(200, {
      "content-type": mime[extname(file)] || "application/octet-stream",
      "cross-origin-opener-policy": "same-origin",
      "cross-origin-embedder-policy": "require-corp",
      "cross-origin-resource-policy": "same-origin",
      "cache-control": "no-store",
    }).end(bytes);
  } catch {
    sendFixedText(res, 500, "cannot read fixture");
  }
});

// Leave the worklet and analyser running. Silence every output path, including
// the player's unlock buffer, before any page code gets a chance to connect it.
function muteOutput() {
  const connect = AudioNode.prototype.connect;
  AudioNode.prototype.connect = function (target, ...args) {
    if (target !== this.context.destination) return connect.call(this, target, ...args);
    const mute = this.context.createGain();
    mute.gain.value = 0;
    connect.call(mute, target);
    connect.call(this, mute, ...args);
    return target;
  };
}

// Let layout and pending ResizeObserver callbacks complete before a new
// lifecycle. Keep listening for page errors through the following paint.
async function settleLayout(page) {
  await page.evaluate(async () => {
    await document.fonts.ready;
    await new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)));
  });
}

async function openEditor(page) {
  await settleLayout(page);
  await page.locator("#ov-start").click();
  await page.waitForFunction(() => window.__demo?.started &&
    !document.querySelector(".pw-customui-loading"));
  const editor = await page.evaluate(() => {
    const { ctx, customUi, wam } = window.__player.state;
    const canvas = document.getElementById("pulp-ui-canvas");
    return { name: wam.descriptor.name, isolated: crossOriginIsolated, audio: ctx.state,
      worklet: wam.audioNode instanceof AudioWorkletNode,
      editor: !!customUi && !!canvas?.getContext("webgl2"), width: canvas?.width, height: canvas?.height };
  });
  assert(editor.isolated && editor.audio === "running" && editor.worklet &&
    editor.editor && editor.width > 0 && editor.height > 0, JSON.stringify(editor));
  // Read the composed image. A valid context alone can still be an empty
  // editor, and reading a WebGL framebuffer outside its paint can give zeros.
  const png = await page.locator("#pulp-ui-canvas").screenshot();
  editor.colors = await page.evaluate(async bytes => {
    const image = new Image();
    image.src = "data:image/png;base64," + bytes;
    await image.decode();
    const probe = document.createElement("canvas");
    probe.width = 128;
    probe.height = 96;
    const ctx = probe.getContext("2d");
    ctx.drawImage(image, 0, 0, probe.width, probe.height);
    return new Set(new Uint32Array(ctx.getImageData(0, 0, probe.width, probe.height).data.buffer)).size;
  }, png.toString("base64"));
  assert(editor.colors > 64, "blank or incomplete editor");
  return editor;
}

async function closeEditor(page) {
  await page.evaluate(() => {
    window.previousContext = window.__player.state.ctx;
    window.previousEditor = document.getElementById("pulp-ui-canvas");
  });
  await page.locator("#stop").click();
  await page.waitForFunction(() => !window.__demo.started && !window.__player.state.customUi &&
    !document.getElementById("pulp-ui-canvas") &&
    !window.__player.state.ctx && window.previousContext.state === "closed");
  await settleLayout(page);
  assert(await page.evaluate(() => !window.previousEditor.isConnected &&
    !document.getElementById("pulp-ui-canvas")), "editor reappeared after stop");
}

// Use the audio clock so one slow frame cannot masquerade as a block of silence.
async function measure({ abi, restore }) {
  const { ctx, wam, analyser, params } = window.__player.state;
  const param = name => params.find(p => p.label === name).id;
  const mix = param("Mix"), gain = param("Gain");
  const settle = async seconds => {
    const end = ctx.currentTime + seconds;
    while (ctx.currentTime < end) await new Promise(resolve => setTimeout(resolve, 16));
  };
  const rms = async node => {
    await settle(node.fftSize / ctx.sampleRate + 0.08);
    const samples = new Float32Array(node.fftSize);
    node.getFloatTimeDomainData(samples);
    return Math.sqrt(samples.reduce((sum, x) => sum + x * x, 0) / samples.length);
  };
  await window.__setSource("off");
  const tone = ctx.createOscillator(), trim = ctx.createGain();
  tone.frequency.value = 440;
  trim.gain.value = 0.025;
  // Give both ABIs the identical stereo fixture. Their adapters differ in
  // whether they duplicate a single input channel or zero-fill the second.
  const stereo = ctx.createChannelMerger(2);
  tone.connect(trim);
  trim.connect(stereo, 0, 0);
  trim.connect(stereo, 0, 1);
  stereo.connect(wam.audioNode);
  tone.start();
  const initial = await wam.getParameterValue(gain);
  if (restore) {
    await wam.setState(Uint8Array.from(restore));
  } else {
    wam.setParameterValue(mix, 100);
    wam.setParameterValue(gain, -6);
  }
  // Let the previous source decay through the default 1.5 second impulse.
  await settle(1.7);
  const quiet = await rms(analyser);
  const savedGain = await wam.getParameterValue(gain);
  const savedMix = await wam.getParameterValue(mix);
  const saved = Array.from(await wam.getState());
  wam.setParameterValue(gain, 0);
  const loud = await rms(analyser);
  const changed = await wam.getParameterValue(gain);
  await wam.setState(Uint8Array.from(saved));
  const restored = await rms(analyser);
  const final = await wam.getParameterValue(gain);
  tone.stop();
  const notes = await wam.createSecondary(abi === "wam"
    ? { dsp: "/notes/wam-dsp.js", processor: "/notes/wam-processor.js" }
    : { dsp: "/notes/TestTone.wasm", processor: "/vendor-player/vendor/pulp-wasm/wclap-processor.js" });
  const meter = ctx.createAnalyser();
  notes.audioNode.connect(meter).connect(ctx.destination);
  const before = await rms(meter);
  notes.scheduleMidi(0x90, 69, 100);
  const on = await rms(meter);
  notes.scheduleMidi(0x80, 69, 0);
  const off = await rms(meter);
  notes.destroy();
  meter.disconnect();
  return { saved, initial, savedGain, savedMix, changed, final, quiet, loud, restored, before, on, off };
}

async function check(browser, engine, abi, base) {
  const page = await browser.newPage({ viewport: { width: 1050, height: 900 } });
  const errors = [];
  assets.clear();
  page.on("pageerror", e => { errors.push(e.message); console.error(e.message); });
  page.on("console", m => {
    // Firefox sends the worklet's stderr to console.error, including startup
    // messages. Prefer the severity recorded by the processor when present.
    const severity = m.text().match(/^\[pulp:(info|warning|error)\]/)?.[1] ?? m.type();
    if (severity === "error" || /customUi (failed|destroy|threw)/.test(m.text())) errors.push(m.text());
    if (severity === "warning") console.warn(m.text().slice(0, 400));
  });
  page.on("response", r => {
    if (r.status() >= 400) errors.push(r.status() + " " + r.url());
  });
  await page.addInitScript(muteOutput);
  const levels = [];
  try {
    await page.goto(base + "/super-convolver/" + abi + "/");
    let restore = null;
    for (const action of ["start", "reopen", "reload"]) {
      if (action === "reload") await page.reload();
      const editor = await openEditor(page);
      const { saved, ...m } = await page.evaluate(measure, { abi, restore });
      console.log(JSON.stringify({ engine, abi, action, editor, bytes: saved.length,
        magic: String.fromCharCode(...saved.slice(0, 4)), ...m }));
      assert(saved.length > 8);
      assert.equal(String.fromCharCode(...saved.slice(0, 4)), "PLST");
      if (restore) assert.deepEqual(saved, restore, "state bytes after restart");
      assert.equal(m.initial, 0);
      assert.equal(m.savedGain, -6);
      assert.equal(m.savedMix, 100);
      assert.equal(m.changed, 0);
      assert.equal(m.final, -6);
      assert(m.quiet > 1e-6 && Math.abs(20 * Math.log10(m.loud / m.quiet) - 6) < 0.5,
        "expected 6 dB of gain in the worklet output");
      assert(Math.abs(m.restored / m.quiet - 1) < 0.06, "state did not restore the signal level");
      assert(m.before === 0 && m.on > 0.001 && m.off === 0, "MIDI must gate the test tone");
      restore ??= saved;
      await closeEditor(page);
      levels.push(m.quiet);
    }
    assert.deepEqual(errors, []);
    const dsp = abi === "wam" ? "wam-dsp.js" : "SuperConvolver.wasm";
    for (const file of [dsp, "PulpSuperConvolverUi.wasm"])
      assert(assets.has("/super-convolver/" + abi + "/" + file), "did not load " + file);
    const instrument = abi === "wam" ? "/notes/wam-dsp.js" : "/notes/TestTone.wasm";
    assert(assets.has(instrument), "did not load " + instrument);
    return levels;
  } finally {
    await page.close();
  }
}

await new Promise(resolve => server.listen(0, LOOPBACK_HOST, resolve));
try {
  const base = "http://" + LOOPBACK_HOST + ":" + server.address().port;
  for (const engine of engines) {
    const chrome = process.env.CHROME_PATH || "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome";
    const type = new Map([["chrome", chromium], ["firefox", firefox], ["webkit", webkit]]).get(engine);
    assert(type, "unknown browser " + engine);
    const browser = await type.launch({
      headless: true, ...(engine === "chrome" ? { executablePath: chrome, args: ["--mute-audio"] } : {}),
    });
    try {
      console.log(engine, browser.version());
      const levels = {};
      for (const abi of ["wam", "wclap"]) {
        let timeout;
        try {
          levels[abi] = await Promise.race([check(browser, engine, abi, base), new Promise((_, reject) => {
            timeout = setTimeout(() => reject(new Error("lifecycle timeout " + engine + " " + abi)), 90000);
          })]);
        } finally {
          clearTimeout(timeout);
        }
      }
      for (const [i, level] of levels.wam.entries())
        assert(Math.abs(level / levels.wclap[i] - 1) < 0.06,
          "downmixed output level differs across formats");
      console.log(engine, "both formats passed");
    } finally {
      await browser.close();
      console.log(engine, "closed");
    }
  }
} finally {
  server.close();
}
