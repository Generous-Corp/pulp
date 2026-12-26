// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import {
  mkdtemp,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import test from "node:test";

import {
  CAPTURE_DEADLINE_MS,
  captureCaseTimeout,
  escapeRegExp,
  execute,
  installedBrowser,
  laidOutNodes,
  rgbaPixel,
  runCapture,
} from "./capture_integration_support.mjs";

test("device-scale capture keeps fractional CSS boxes and records the painted grid",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-paint-grid-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html><style>
        html,body{margin:0;width:80px;height:60px;background:white}
        main{width:80px;height:60px}
        div{position:absolute;left:10.25px;top:12.5px;width:20.5px;height:8.25px;
          overflow:hidden}
        span{display:block;width:40px;height:20px;background:red}
      </style><main><div><span></span></div></main>`);
      await runCapture(script, browser, input, root, output, 80, 60);
      const snapshot = JSON.parse(await readFile(path.join(output, "dom-snapshot.json"), "utf8"));
      const box = laidOutNodes(snapshot).find((n) => n.tag === "div");
      const layout = snapshot.documents[0].layout;
      assert.deepEqual(layout.bounds[layout.nodeIndex.indexOf(box.node_index)],
        [10.25, 12.5, 20.5, 8.25]);
      const png = await readFile(path.join(output, "browser.png"));
      // Read Chromium's actual overflow clip on all four sides. An emulated
      // DPR over a CSS-pixel browser would put its top at 26 and left at 20.
      for (const [x, y] of [[21, 30], [61, 30], [40, 25], [40, 41]])
        assert.deepEqual(rgbaPixel(png, x, y), [255, 0, 0, 255], `inside ${x},${y}`);
      for (const [x, y] of [[20, 30], [62, 30], [40, 24], [40, 42]])
        assert.deepEqual(rgbaPixel(png, x, y), [255, 255, 255, 255], `outside ${x},${y}`);
      assert.equal(snapshot.paintDeviceScale, 2);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("indicator-free capture removes only declared moving art",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-static-art-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html><style>
        html,body{margin:0;width:80px;height:60px;background:#246}
        .body{position:absolute;left:10px;top:10px;width:50px;height:40px;background:#ca8}
        .pointer{position:absolute;left:23px;top:4px;width:4px;height:28px;background:#f00}
      </style><div class="body" data-pulp-kind="knob">
        <div class="pointer" data-pulp-indicator></div></div>`);
      await runCapture(script, browser, input, root, output, 80, 60);
      const original = await readFile(path.join(output, "browser.png"));
      const clean = await readFile(path.join(output, "browser-static.png"));
      assert.deepEqual(rgbaPixel(original, 100, 90), rgbaPixel(clean, 100, 90),
        "pixels outside the declared indicator stay exact");
      assert.deepEqual(rgbaPixel(original, 100, 90), [204, 170, 136, 255]);
      assert.deepEqual(rgbaPixel(original, 70, 40), [255, 0, 0, 255]);
      assert.deepEqual(rgbaPixel(clean, 70, 40), [204, 170, 136, 255],
        "the clean frame reveals the exact body beneath moving art");
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// The capture emulates its DPR, and Chrome composites a backdrop-filter at
// the browser's own device scale. With the two disagreeing, a frosted box over
// fine lines came back with unblurred streaks of them; a plain screenshot of
// the same page at the same scale is one even colour across the box.
test("a frosted box captures blurred evenly at the capture scale",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-backdrop-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      const lines = Array.from({ length: 12 }, (_, i) =>
        `<div class="grid" style="left:${5 + i * 10}px"></div>`).join("");
      await writeFile(input, `<!doctype html><style>
        html,body{margin:0;width:120px;height:80px;background:#0b0f14}
        .grid{position:absolute;top:0;width:1px;height:80px;background:#8090a0}
        .frost{position:absolute;left:20px;top:10px;width:80px;height:60px;
          background:rgba(12,16,22,.5);backdrop-filter:blur(8px)}
      </style>${lines}<div class="frost"></div>`);
      await runCapture(script, browser, input, root, output, 120, 80);
      const png = await readFile(path.join(output, "browser.png"));
      // Device pixels of the box at DPR 2, every 8th one in each direction.
      const reds = [];
      for (let y = 20; y < 140; y += 8)
        for (let x = 40; x < 200; x += 8) reds.push(rgbaPixel(png, x, y)[0]);
      assert.ok(Math.max(...reds) - Math.min(...reds) <= 2,
        `the blurred box is one colour, red ${Math.min(...reds)}..${Math.max(...reds)}`);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// The UA canvas follows the root's used color-scheme, set by CSS or by a
// color-scheme meta tag; the capture records the colour Chromium resolved,
// and it must be the colour Chromium painted outside every box.
test("capture records the UA canvas colour Chromium painted",
  { timeout: captureCaseTimeout(4) }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-ua-canvas-"));
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    const panel = "main{width:20px;height:20px;background:#357}</style><main></main>";
    const cases = [
      ["light", `<!doctype html><style>${panel}`, "rgb(255, 255, 255)"],
      ["root-dark", `<!doctype html><style>:root{color-scheme:dark}${panel}`,
        "rgb(18, 18, 18)"],
      ["meta-dark",
        `<!doctype html><meta name="color-scheme" content="dark"><style>${panel}`,
        "rgb(18, 18, 18)"],
      // The canvas takes the root's scheme, not the body's.
      ["body-dark", `<!doctype html><style>body{color-scheme:dark}${panel}`,
        "rgb(255, 255, 255)"],
    ];
    try {
      for (const [name, html, expected] of cases) {
        const input = path.join(root, `${name}.html`);
        const output = path.join(root, name);
        await writeFile(input, html);
        await runCapture(script, browser, input, root, output, 120, 80);
        const snapshot = JSON.parse(
          await readFile(path.join(output, "dom-snapshot.json"), "utf8"));
        const painted = rgbaPixel(
          await readFile(path.join(output, "browser.png"), null), 230, 150);
        assert.equal(snapshot.documentCanvas?.schema, "pulp-document-canvas-v1", name);
        assert.equal(snapshot.documentCanvas.canvas_color, expected, name);
        assert.equal(snapshot.documentCanvas.canvas_color,
          `rgb(${painted.slice(0, 3).join(", ")})`, `${name} painted`);
        // The probe left nothing behind in the captured tree.
        assert.ok(!snapshot.strings.includes("PULP-DOCUMENT-CANVAS-PROBE"), name);
      }
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("a panel without declared indicators reuses its exact screenshot",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-static-zero-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input,
        `<!doctype html><style>html,body{margin:0}main{width:40px;height:30px;background:#357}</style><main></main>`);
      await runCapture(script, browser, input, root, output, 40, 30);
      assert.deepEqual(
        await readFile(path.join(output, "browser-static.png")),
        await readFile(path.join(output, "browser.png")),
        "zero-indicator capture publishes the original stable bytes");
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// Pixels are read with virtual time running, so the JS freeze is the only
// thing holding a canvas animation still. A page that repaints on every frame
// without touching the DOM settles the document sample immediately and then
// keeps the compositor busy forever, so this fails loudly — as a timeout or as
// capture-frame-not-deterministic — if the freeze ever stops taking effect.
test("real browser capture freezes a canvas animation and names its browser",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-canvas-freeze-"));
    const input = path.join(root, "animated.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html>
<style>
  body { margin: 0; background: #111; }
  canvas { display: block; }
</style>
<canvas id="surface" width="320" height="240"></canvas>
<script>
  const context = document.getElementById('surface').getContext('2d');
  let frame = 0;
  const paint = () => {
    frame += 1;
    context.fillStyle = 'hsl(' + (frame * 37 % 360) + ' 80% 50%)';
    context.fillRect(0, 0, 320, 240);
    requestAnimationFrame(paint);
  };
  requestAnimationFrame(paint);
</script>
`);
      const run = await execute(process.execPath, [
        script,
        "capture",
        "--browser", browser,
        "--input", input,
        "--root", root,
        "--output", output,
        "--initial-width", "320",
        "--initial-height", "240",
        "--dpr", "2",
        "--timeout-ms", String(CAPTURE_DEADLINE_MS),
      ], { maxBuffer: 1024 * 1024 });

      const envelope = JSON.parse(
        await readFile(path.join(output, "capture.json"), "utf8"));
      assert.match(envelope.provenance.browser.version, /^\d+\./);
      assert.match(
        run.stderr,
        new RegExp(`\\[browser-capture\\] browser=[^/]+/${
          escapeRegExp(envelope.provenance.browser.version)} `));
      const snapshot = JSON.parse(
        await readFile(path.join(output, "dom-snapshot.json"), "utf8"));
      const document = snapshot.documents[0];
      const canvasIndex = document.nodes.nodeName.findIndex(
        (name) => String(snapshot.strings[name]).toLowerCase() === "canvas");
      assert.notEqual(canvasIndex, -1);
      const backendNodeId = document.nodes.backendNodeId[canvasIndex];
      const canvasAsset = envelope.assets.find(
        (asset) => asset.kind === "canvas-snapshot");
      assert.deepEqual(canvasAsset, {
        id: `canvas:${backendNodeId}`,
        kind: "canvas-snapshot",
        mime_type: "image/png",
        path: `canvas-${backendNodeId}.png`,
        sha256: canvasAsset.sha256,
        // Canvas evidence is a browser-composited viewport plane at capture
        // DPR, not the element's untransformed backing-store bitmap.
        width_px: 640,
        height_px: 480,
        backend_node_id: backendNodeId,
        bounds: canvasAsset.bounds,
      });
      assert.match(canvasAsset.sha256, /^[0-9a-f]{64}$/);
      const canvasPng = await readFile(path.join(output, canvasAsset.path));
      assert.equal(
        createHash("sha256").update(canvasPng).digest("hex"),
        canvasAsset.sha256);
      const [red, green, blue, alpha] = rgbaPixel(canvasPng, 40, 80);
      assert.ok(red + green + blue > 80 && alpha > 240);

      const compositeAsset = envelope.assets.find(
        (asset) => asset.kind === "canvas-composite-evidence");
      assert.deepEqual(compositeAsset, {
        id: "evidence:browser-canvas-composite",
        kind: "canvas-composite-evidence",
        mime_type: "image/png",
        path: "browser-canvas-composite.png",
        sha256: compositeAsset.sha256,
        width_px: 640,
        height_px: 480,
        changed_pixels: compositeAsset.changed_pixels,
      });
      assert.match(compositeAsset.sha256, /^[0-9a-f]{64}$/);
      assert.ok(compositeAsset.changed_pixels > 0);
      const compositePng = await readFile(
        path.join(output, compositeAsset.path));
      assert.equal(
        createHash("sha256").update(compositePng).digest("hex"),
        compositeAsset.sha256);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// A full-panel canvas often sizes its backing store from a resize observer or
// window resize handler. Chrome's beyond-viewport screenshot path can deliver
// that resize even when the settled document exactly fills the active
// viewport. The handler clears the backing store, and the capture has already
// disabled rAF, so a second paint cannot repair the accepted frame.
// Chromium draws a canvas bitmap inside the element's content box; the border
// and padding are the element's own box paint. The isolated canvas plane must
// put the bitmap there too, or every importer that places the plane at page
// geometry draws the drawing stretched across the border.
test("canvas plane holds the bitmap in the content box, not the border box",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-canvas-content-box-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      // Border box 20..148 x 20..108 CSS px; content box 30..138 x 30..98
      // (6px border + 4px padding on every side).
      await writeFile(input, `<!doctype html>
<style>
  body { margin: 0; background: #111; }
  canvas { position: absolute; left: 20px; top: 20px; border: 6px solid #444;
           padding: 4px; background: #222; }
</style>
<canvas id="surface" width="108" height="68"></canvas>
<script>
  const context = document.getElementById("surface").getContext("2d");
  context.fillStyle = "rgb(210, 40, 70)";
  context.fillRect(0, 0, 108, 68);
</script>
`);
      await runCapture(script, browser, input, root, output, 240, 160);
      const envelope = JSON.parse(
        await readFile(path.join(output, "capture.json"), "utf8"));
      const canvasAsset = envelope.assets.find(
        (asset) => asset.kind === "canvas-snapshot");
      assert.ok(canvasAsset, "canvas must be captured as a plane");
      const plane = await readFile(path.join(output, canvasAsset.path));
      // Device px at DPR 2. Inside the content box: the bitmap.
      const inside = rgbaPixel(plane, 2 * 31, 2 * 31);
      assert.ok(inside[0] > 180 && inside[1] < 80 && inside[3] > 240,
        `content box lost the bitmap: rgba(${inside.join(", ")})`);
      // On the border and in the padding: nothing from the bitmap.
      for (const [x, y] of [[2 * 22, 2 * 60], [2 * 28, 2 * 60], [2 * 80, 2 * 27]]) {
        const pixel = rgbaPixel(plane, x, y);
        assert.ok(pixel[3] < 16,
          `bitmap stretched into the box at (${x}, ${y}): rgba(${pixel.join(", ")})`);
      }
      // Chromium's own frame agrees: the bitmap starts at the content box.
      const screenshot = await readFile(path.join(output, "browser.png"));
      const padding = rgbaPixel(screenshot, 2 * 28, 2 * 60);
      assert.ok(padding[0] < 80, `padding is not box paint: rgba(${padding.join(", ")})`);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("viewport capture preserves a canvas across resize-sensitive panels",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-canvas-resize-sensitive-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html>
<style>
  html, body { margin: 0; width: 320px; height: 240px; overflow: hidden; }
  canvas { position: absolute; inset: 0; width: 100%; height: 100%; }
</style>
<canvas id="surface"></canvas>
<script>
  const canvas = document.getElementById("surface");
  const resize = () => {
    canvas.width = innerWidth * devicePixelRatio;
    canvas.height = innerHeight * devicePixelRatio;
  };
  resize();
  window.addEventListener("resize", resize);
  const context = canvas.getContext("2d");
  context.fillStyle = "rgb(210, 40, 70)";
  context.fillRect(0, 0, canvas.width, canvas.height);
</script>
`);
      await runCapture(script, browser, input, root, output, 320, 240);
      const screenshot = await readFile(path.join(output, "browser.png"));
      const [red, green, blue, alpha] = rgbaPixel(screenshot, 100, 100);
      assert.ok(red > 180 && green < 80 && blue < 110 && alpha > 240,
        `resize-sensitive canvas was lost: rgba(${red}, ${green}, ${blue}, ${alpha})`);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// A genuine overflow frame still uses captureBeyondViewport, but a canvas with
// stable backing dimensions is safe to include in it. Keep this positive case
// beside the refusal control below so a future guard cannot simply reject every
// overflow canvas and call that fidelity.
test("overflow capture preserves a stable canvas and its full extent",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-canvas-overflow-stable-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html>
<style>
  html, body { margin: 0; width: 320px; height: 500px; overflow: hidden; }
  canvas { display: block; width: 320px; height: 500px; }
</style>
<canvas id="surface" width="640" height="1000"></canvas>
<script>
  const canvas = document.getElementById("surface");
  const context = canvas.getContext("2d");
  context.fillStyle = "rgb(210, 40, 70)";
  context.fillRect(0, 0, canvas.width, canvas.height);
</script>
`);
      await runCapture(script, browser, input, root, output, 320, 240);
      const screenshot = await readFile(path.join(output, "browser.png"));
      const [red, green, blue, alpha] = rgbaPixel(screenshot, 100, 700);
      assert.ok(red > 180 && green < 80 && blue < 110 && alpha > 240,
        `stable overflow canvas was lost: rgba(${red}, ${green}, ${blue}, ${alpha})`);
      const envelope = JSON.parse(
        await readFile(path.join(output, "capture.json"), "utf8"));
      assert.equal(envelope.reference.logical_width, 320);
      assert.equal(envelope.reference.logical_height, 500);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// This is the planted negative control for the overflow guard. Chrome's
// beyond-viewport path dispatches resize, the handler clears the canvas, and a
// successful exit would publish a blank frame unless the capture refuses it.
test("overflow capture refuses a canvas changed by the resize path",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-canvas-overflow-resize-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html>
<style>
  html, body { margin: 0; width: 320px; height: 500px; overflow: hidden; }
  canvas { display: block; width: 320px; height: 500px; }
</style>
<canvas id="surface"></canvas>
<script>
  const canvas = document.getElementById("surface");
  const resize = () => {
    canvas.width = innerWidth * devicePixelRatio;
    canvas.height = innerHeight * devicePixelRatio;
  };
  resize();
  window.addEventListener("resize", resize);
  const context = canvas.getContext("2d");
  context.fillStyle = "rgb(210, 40, 70)";
  context.fillRect(0, 0, canvas.width, canvas.height);
</script>
`);
      await assert.rejects(execute(process.execPath, [
        script,
        "capture",
        "--browser", browser,
        "--input", input,
        "--root", root,
        "--output", output,
        "--initial-width", "320",
        "--initial-height", "240",
        "--dpr", "2",
        "--timeout-ms", String(CAPTURE_DEADLINE_MS),
      ], { maxBuffer: 1024 * 1024 }), (error) => {
        assert.ok(error.stderr.includes("capture-canvas-overflow-resize"));
        assert.ok(error.stderr.includes("refusing to publish incomplete canvas evidence"));
        return true;
      });
      const diagnostic = JSON.parse(
        await readFile(path.join(output, "capture-error.json"), "utf8"));
      assert.equal(diagnostic.code, "capture-canvas-overflow-resize");
      assert.equal(
        diagnostic.message.includes("refusing to publish incomplete canvas evidence"),
        true);
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

// The capture is what decides what can ever be drawn. Every assertion here is
// a property whose absence renders as a plausible wrong picture: a tiled grid
// collapsed to one hairline, a dashed left edge silently gone, a layered panel
// stacked by a z-index guess instead of by Chromium's answer.
test("real browser capture round-trips whole-panel paint properties",
  { timeout: captureCaseTimeout() }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) {
      context.skip("no compatible system browser is installed");
      return;
    }

    const root = await mkdtemp(
      path.join(os.tmpdir(), "pulp-browser-paint-properties-"));
    const input = path.join(root, "panel.html");
    const output = path.join(root, "capture");
    const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
    try {
      await writeFile(input, `<!doctype html>
<style>
  html, body { margin: 0; width: 320px; height: 240px; overflow: hidden; }
  body { background: #111; color: #eee; font: 12px sans-serif; }
  /* The standard CSS grid idiom: one hard-stop gradient, tiled. The column
     count exists only in background-size. */
  #grid-x {
    position: absolute; inset: 0;
    background-image: linear-gradient(to right,
      rgba(255,255,255,.25) 0 1px, transparent 1px 100%);
    background-size: 12.5% 100%;
    /* Every value here is deliberately NOT the CSS initial value, so an
       assertion that passes cannot be passing on a default. */
    background-position: 4px 6px;
    background-repeat: repeat-x;
    background-origin: border-box;
    background-clip: content-box;
  }
  #edges {
    position: absolute; left: 20px; top: 20px; width: 120px; height: 40px;
    border-width: 2px 3px 4px 5px;
    border-color: #f00 #0f0 #00f #ff0;
    border-top-style: none;
    border-right-style: solid;
    border-bottom-style: dotted;
    border-left-style: dashed;
    outline: 2px dotted rgb(10, 200, 240);
    outline-offset: 3px;
  }
  #typo {
    position: absolute; left: 20px; top: 90px;
    word-spacing: 7px;
    text-decoration-line: underline;
    text-decoration-color: rgb(240, 90, 10);
    text-decoration-style: wavy;
    text-decoration-thickness: 3px;
    text-underline-offset: 4px;
  }
  #generated::before { content: "GENERATED"; }
  /* opacity < 1 makes #context a stacking context, so #deep cannot escape it
     however large its z-index. A z-index sort disagrees with Chromium here. */
  #context { position: absolute; left: 20px; top: 130px; z-index: 1; opacity: .99; }
  #deep { position: relative; z-index: 999; }
  #sibling { position: absolute; left: 20px; top: 170px; z-index: 2; }
</style>
<div id="grid-x"></div>
<div id="edges"></div>
<div id="typo">spaced out words</div>
<div id="generated"></div>
<div id="context"><button id="deep">DEEP</button></div>
<button id="sibling">SIBLING</button>
`);
      await execute(process.execPath, [
        script,
        "capture",
        "--browser", browser,
        "--input", input,
        "--root", root,
        "--output", output,
        "--initial-width", "320",
        "--initial-height", "240",
        "--dpr", "2",
        "--timeout-ms", String(CAPTURE_DEADLINE_MS),
      ], { maxBuffer: 1024 * 1024 });

      const snapshot = JSON.parse(
        await readFile(path.join(output, "dom-snapshot.json"), "utf8"));
      const laidOut = laidOutNodes(snapshot);
      const byId = new Map(
        laidOut.filter((node) => node.attributes.id)
          .map((node) => [node.attributes.id, node]));

      const grid = byId.get("grid-x");
      assert.ok(grid, "the tiled-gradient node must reach the snapshot");
      assert.equal(grid.style["background-size"], "12.5% 100%",
        "without this exact value the grid lowers to a single 1px line");
      assert.equal(grid.style["background-repeat"], "repeat-x");
      assert.equal(grid.style["background-position"], "4px 6px");
      assert.equal(grid.style["background-origin"], "border-box");
      assert.equal(grid.style["background-clip"], "content-box");

      const edges = byId.get("edges");
      assert.ok(edges, "the mixed-edge border node must reach the snapshot");
      assert.equal(edges.style["border-left-style"], "dashed",
        "a dashed left border must survive a capture that used to read " +
        "only the top edge");
      assert.equal(edges.style["border-top-style"], "none");
      assert.equal(edges.style["border-right-style"], "solid");
      assert.equal(edges.style["border-bottom-style"], "dotted");
      assert.equal(edges.style["outline-style"], "dotted");
      assert.equal(edges.style["outline-width"], "2px");
      assert.equal(edges.style["outline-offset"], "3px");
      assert.equal(edges.style["outline-color"], "rgb(10, 200, 240)");

      const typo = byId.get("typo");
      assert.equal(typo.style["word-spacing"], "7px");
      assert.equal(typo.style["text-decoration-color"], "rgb(240, 90, 10)");
      assert.equal(typo.style["text-decoration-style"], "wavy");
      assert.equal(typo.style["text-decoration-thickness"], "3px");
      assert.equal(typo.style["text-underline-offset"], "4px");

      // The ::before box is its own laid out node with no DOM text child, so
      // `content` is the only place its text exists.
      const generated = laidOut.filter(
        (node) => node.style.content.includes("GENERATED"));
      assert.equal(generated.length, 1,
        "generated content must be recoverable from the capture");
      assert.equal(generated[0].tag, "::before");

      // Paint order in the report is Chromium's, verified against the array
      // Chromium returned rather than against a rule we reimplemented.
      //
      // The anchor is the node's own id in the page source, NOT the candidate's
      // backend id: the candidate's backend id comes from the same element walk
      // as its paint order, so checking one against the other would agree even
      // when both point at the wrong node. This page puts a ::before ahead of
      // both buttons for exactly that reason -- counting pseudo boxes as
      // elements hands #deep the data of #context.
      const report = JSON.parse(
        await readFile(path.join(output, "semantic-report.json"), "utf8"));
      const deep = byId.get("deep");
      const sibling = byId.get("sibling");
      const byName = new Map(
        report.candidates.map((candidate) => [candidate.name, candidate]));
      for (const [name, node] of [["DEEP", deep], ["SIBLING", sibling]]) {
        const candidate = byName.get(name);
        assert.ok(candidate, `${name} must be recognised as a candidate`);
        assert.equal(candidate.backend_node_id, node.backend_node_id,
          `${name} must resolve to its own snapshot node`);
        assert.equal(candidate.paint_order, node.paint_order,
          `${name} must carry the paint order Chromium reported for it`);
      }
      assert.equal(report.summary.paint_ordered, report.candidates.length);

      // A z-index sort would put #deep (999) above #sibling (2). Chromium does
      // not, because #deep is trapped in the stacking context #context created
      // with opacity < 1. Consuming the reported order is what gets this right.
      assert.ok(deep.paint_order < sibling.paint_order,
        "Chromium paints the stacking-context-trapped node first; a z-index " +
        "sort would invert this pair");
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });
