// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { access, cp, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import test from "node:test";

import {
  captureCaseTimeout,
  installedBrowser,
  runCapture,
} from "./capture_integration_support.mjs";

const script = fileURLToPath(new URL("./capture.mjs", import.meta.url));
const fixture = fileURLToPath(new URL(
  "../../../test/fixtures/browser-capture-font-face-url/", import.meta.url));
const sha256 = (bytes) => createHash("sha256").update(bytes).digest("hex");

test("captured face metrics match browser baselines at device scale",
  { timeout: captureCaseTimeout(1) }, async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-font-baselines-"));
    try {
      // A zero-height inline block sits on the baseline. Its top and the
      // text bounds measure both sides independently of the canvas API.
      const input = path.join(root, "panel.html");
      const output = path.join(root, "capture");
      await writeFile(input, `<!doctype html><style>
        body { margin: 0; color: #111; background: #fff; }
        p { margin: 0; font: 16px/1.2 sans-serif; }
        span { display: inline-block; width: 0; height: 0; vertical-align: baseline; }
      </style>
      <p>Regular text<span></span></p>
      <p style="font: bold 33.5px/1.2 serif">Bold text<span></span></p>
      <p style="font: italic 17px/1.2 serif">Italic text<span></span></p>
      <p style="font: 25px/1.2 monospace">Mono text<span></span></p>`);
      await runCapture(script, browser, input, root, output, 640, 320);
      const read = async (name) => JSON.parse(await readFile(path.join(output, name), "utf8"));
      const bytes = await readFile(path.join(output, "dom-snapshot.json"));
      const snapshot = JSON.parse(bytes.toString("utf8"));
      const { nodes, layout } = snapshot.documents[0];
      const { runs, snapshot_sha256 } = await read("platform-fonts.json");
      assert.equal(snapshot_sha256, sha256(bytes));
      assert.equal((await read("capture.json")).documents[0].snapshot_sha256, snapshot_sha256);
      assert.equal(runs.length, 4);
      for (const run of runs) {
        const marker = run.layout_index + 1;
        const node = layout.nodeIndex[marker];
        assert.equal(snapshot.strings[nodes.nodeName[node]], "SPAN");
        assert.equal(nodes.parentIndex[node], run.owner_node_index);
        const [, top, , height] = layout.bounds[run.layout_index];
        const [, baseline] = layout.bounds[marker];
        assert.deepEqual(run.line_metrics, {
          ascent: baseline - top, descent: top + height - baseline,
        }, run.requested.font_family);
      }
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("a plain page's url() @font-face files are carried with their descriptors",
  { timeout: captureCaseTimeout(1), skip: process.platform === "win32" },
  async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const output = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-font-faces-"));
    try {
      await runCapture(script, browser, path.join(fixture, "panel.html"), fixture,
        output, 480, 200);
      const record = JSON.parse(await readFile(path.join(output, "font-faces.json"), "utf8"));
      const regular = sha256(await readFile(path.join(fixture, "fonts/Jost-Regular.ttf")));
      const bold = sha256(await readFile(path.join(fixture, "fonts/Jost-Bold.ttf")));
      // The unused family was never fetched, so it is not here.
      assert.deepEqual(record.faces.map((face) =>
        [face.family, face.weight, face.style, face.format, face.source, face.sha256]), [
        ["Pulp Page Face", "400", "normal", "truetype",
          "pulp-capture:///fonts/Jost-Regular.ttf", regular],
        ["Pulp Page Face", "700", "normal", "truetype",
          "pulp-capture:///fonts/Jost-Bold.ttf", bold],
      ]);
      for (const asset of record.assets) {
        assert.equal(sha256(Buffer.from(asset.data_base64, "base64")), asset.sha256);
        assert.equal(asset.mime_type, "font/ttf");
      }

      // The oracle: Chromium itself reports shaping each paragraph with the
      // page's own face, at the weight the record binds to that file.
      const fonts = JSON.parse(await readFile(path.join(output, "platform-fonts.json"), "utf8"));
      const shaped = new Map();
      for (const run of fonts.runs) {
        const face = [...run.resolved].sort((a, b) => b.glyph_count - a.glyph_count)[0];
        shaped.set(run.requested.font_weight, face);
      }
      for (const [weight, postScript] of [["400", "Jost-Regular"], ["700", "Jost-Bold"]]) {
        assert.equal(shaped.get(weight)?.is_custom_font, true, weight);
        assert.equal(shaped.get(weight)?.post_script_name, postScript, weight);
      }
    } finally {
      await rm(output, { recursive: true, force: true });
    }
  });

test("a page that names a font file it does not have fails the capture by name",
  { timeout: captureCaseTimeout(1), skip: process.platform === "win32" },
  async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-font-missing-"));
    try {
      await cp(path.join(fixture, "fonts"), path.join(root, "fonts"), { recursive: true });
      await writeFile(path.join(root, "panel.html"), `<!doctype html><style>
        @font-face { font-family: 'Absent Face'; src: url('fonts/absent.ttf'); }
        body { margin: 0; width: 200px; height: 80px; font: 20px 'Absent Face', serif; }
      </style><p>Missing font</p>`);
      await assert.rejects(
        runCapture(script, browser, path.join(root, "panel.html"), root,
          path.join(root, "out"), 200, 80),
        (error) => /capture-font-missing/.test(error.stderr) &&
          /"fonts\/absent\.ttf"/.test(error.stderr) &&
          /pulp-capture:\/\/\/fonts\/absent\.ttf/.test(error.stderr));
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });

test("a bundle's Blob fonts are carried with their authored descriptors and materialized ids",
  { timeout: captureCaseTimeout(1), skip: process.platform === "win32" },
  async (context) => {
    const browser = await installedBrowser();
    if (!browser) return context.skip("no compatible system browser is installed");
    const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-blob-fonts-"));
    try {
      await cp(path.join(fixture, "fonts/Jost-Regular.ttf"), path.join(root, "face.ttf"));
      // A loader in the shape of a Claude standalone export: the font is
      // served from a Blob URL inside a DOMParser document that replaces the
      // page, with a zero-padded unicode-range CSSOM would re-serialize.
      await writeFile(path.join(root, "panel.html"), `<!doctype html><body><script>
        (async () => {
          const bytes = await (await fetch("face.ttf")).arrayBuffer();
          const url = URL.createObjectURL(new Blob([bytes], { type: "font/ttf" }));
          const html = "<html><head><style>@font-face{font-family:'Blob Face';" +
            "src:url(" + url + ") format('truetype');font-weight:400;" +
            "unicode-range:U+0000-00FF, U+0131}html,body{margin:0;background:#fff}" +
            "body{width:320px;height:120px;font:24px 'Blob Face'}</style></head>" +
            "<body><p>Blob font</p></body></html>";
          const parsed = new DOMParser().parseFromString(html, "text/html");
          document.documentElement.replaceWith(parsed.documentElement);
        })();
      </script></body>`);
      const output = path.join(root, "out");
      // The flag a plain IR import passes: the faces must not depend on the
      // executable document being read.
      await runCapture(script, browser, path.join(root, "panel.html"), root, output, 320, 120,
        "--omit-materialized-document");
      await assert.rejects(access(path.join(output, "materialized-document.json")),
        { code: "ENOENT" });
      const record = JSON.parse(await readFile(path.join(output, "font-faces.json"), "utf8"));
      const digest = sha256(await readFile(path.join(root, "face.ttf")));
      assert.deepEqual(record.faces.map((face) => [face.family, face.weight,
        face.unicode_range, face.source, face.asset_id]), [
        ["Blob Face", "400", "U+0000-00FF, U+0131", "blob:",
          `pulp-materialized-asset-${digest}`],
      ]);
      assert.equal(record.assets[0].mime_type, "font/ttf");
    } finally {
      await rm(root, { recursive: true, force: true });
    }
  });
