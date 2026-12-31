// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import {
  captureCaseTimeout,
  installedBrowser,
} from "./capture_integration_support.mjs";

// Blocks the page's main thread right after its load event, so its first
// protocol call is never answered, as with a frozen renderer.
const HANG = `addEventListener("load", () => {
  const channel = new MessageChannel();
  channel.port1.onmessage = () => { for (;;) {} };
  channel.port2.postMessage(0);
});
`;

// Runs a capture of a page that hangs, and calls `onRestart` when the capture
// says that it restarts the browser.
async function captureHangingPage(context, deadlineMs, onRestart) {
  const browser = await installedBrowser();
  if (!browser) {
    context.skip("no compatible system browser is installed");
    return undefined;
  }
  const root = await mkdtemp(path.join(os.tmpdir(), "pulp-browser-page-loss-"));
  context.after(() => rm(root, { recursive: true, force: true }));
  const input = path.join(root, "panel.html");
  const script = path.join(root, "hang.js");
  const output = path.join(root, "capture");
  await writeFile(script, HANG);
  await writeFile(input, `<!doctype html><script src="hang.js"></script>
<style>html,body{margin:0}#panel{width:320px;height:240px;background:#246}</style>
<div id="panel"></div>
`);
  const child = spawn(process.execPath, [
    fileURLToPath(new URL("./capture.mjs", import.meta.url)), "capture",
    "--browser", browser, "--input", input, "--root", root,
    "--output", output, "--initial-width", "320", "--initial-height", "240",
    "--dpr", "2", "--timeout-ms", String(deadlineMs),
  ], { stdio: ["ignore", "ignore", "pipe"] });
  let stderr = "";
  let restarted;
  child.stderr.on("data", (chunk) => {
    stderr += String(chunk);
    if (!restarted && stderr.includes("restarting the browser once"))
      restarted = onRestart(script);
  });
  const code = await new Promise((resolve) => child.once("close", resolve));
  await restarted;
  return { code, stderr, output };
}

test("a page lost right after load is captured by one fresh browser",
  { timeout: captureCaseTimeout(1, 18000) }, async (context) => {
    const result = await captureHangingPage(
      context, 18000, (script) => writeFile(script, ""));
    if (!result) return;
    assert.equal(result.code, 0, result.stderr);
    assert.match(result.stderr, /the loaded page is lost: it did not answer/);
    const capture = JSON.parse(
      await readFile(path.join(result.output, "capture.json"), "utf8"));
    assert.equal(capture.reference.logical_width, 320);
  });

test("a page that hangs in both browsers still fails the capture",
  { timeout: captureCaseTimeout(1, 12000) }, async (context) => {
    const result = await captureHangingPage(context, 12000, () => {});
    if (!result) return;
    assert.equal(result.code, 124, result.stderr);
    assert.equal(
      result.stderr.split("restarting the browser once").length, 2);
    assert.match(result.stderr,
      /browser-capture-timeout: .*stalled=Runtime\.evaluate.*the browser had been restarted once/);
  });
