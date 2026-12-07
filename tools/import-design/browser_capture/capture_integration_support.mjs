// SPDX-License-Identifier: MIT
// Shared helpers for the real-browser capture integration suites. The cases
// are split across several *.integration.test.mjs files so the Node runner can
// execute them concurrently: each case spends most of its time waiting on a
// cold Chrome launch or a bounded settle, not on CPU.
import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { readFileSync, realpathSync, statSync } from "node:fs";
import { access } from "node:fs/promises";
import path from "node:path";
import { promisify } from "node:util";
import { inflateSync } from "node:zlib";

export const execute = promisify(execFile);

export function escapeRegExp(value) {
  return String(value).replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
}

// The deadline every real capture in these suites runs under. It is sized for
// the gate VM these suites run on, not for an idle workstation: alone a
// capture finishes in about six seconds, but run beside the other integration
// files on a VM whose host is also building, its screenshot loop has run past
// 15 seconds (`browser-capture-timeout ... stalled=Page.captureScreenshot`).
// These cases prove what a capture records, not how fast it records it, and a
// wedged capture is still bounded by this deadline and the ctest timeout.
export const BASE_CAPTURE_DEADLINE_MS = 30000;

// Captures in flight at once stretch each other, so the deadline grows with
// the width run_integration.mjs chose: half the base again per extra browser.
export function captureDeadlineMs(env = process.env) {
  const inFlight = Number.parseInt(env.PULP_BROWSER_CAPTURE_CONCURRENCY ?? "", 10);
  const width = Number.isInteger(inFlight) && inFlight > 1 ? inFlight : 1;
  return Math.round(BASE_CAPTURE_DEADLINE_MS * (1 + (width - 1) / 2));
}

export const CAPTURE_DEADLINE_MS = captureDeadlineMs();

// Time a case needs beyond its captures' deadlines: Node start-up before the
// deadline is armed, and browser teardown after it expires.
const CAPTURE_OVERHEAD_MS = 10000;

// The node:test timeout for a case that runs `captures` captures in sequence,
// each under `deadlineMs`. A case timeout at or below its own capture deadline
// reports a slow capture as a test-runner timeout that names no phase.
export function captureCaseTimeout(captures = 1, deadlineMs = CAPTURE_DEADLINE_MS) {
  return captures * (deadlineMs + CAPTURE_OVERHEAD_MS);
}

export async function runCapture(script, browser, input, root, output, width, height,
  ...flags) {
  await execute(process.execPath, [
    script, "capture", "--browser", browser, "--input", input,
    "--root", root, "--output", output,
    "--initial-width", String(width), "--initial-height", String(height),
    "--dpr", "2", "--timeout-ms", String(CAPTURE_DEADLINE_MS), ...flags,
  ], { maxBuffer: 1024 * 1024 });
}

export function paeth(left, above, upperLeft) {
  const estimate = left + above - upperLeft;
  const leftDistance = Math.abs(estimate - left);
  const aboveDistance = Math.abs(estimate - above);
  const upperLeftDistance = Math.abs(estimate - upperLeft);
  if (leftDistance <= aboveDistance && leftDistance <= upperLeftDistance)
    return left;
  return aboveDistance <= upperLeftDistance ? above : upperLeft;
}

export function rgbaPixel(png, x, y) {
  let offset = 8;
  let width = 0;
  let height = 0;
  let colorType = 0;
  const compressed = [];
  while (offset + 12 <= png.length) {
    const length = png.readUInt32BE(offset);
    const type = png.subarray(offset + 4, offset + 8).toString("ascii");
    const data = png.subarray(offset + 8, offset + 8 + length);
    offset += length + 12;
    if (type === "IHDR") {
      width = data.readUInt32BE(0);
      height = data.readUInt32BE(4);
      assert.equal(data[8], 8, "capture PNG must use 8-bit channels");
      colorType = data[9];
      assert.ok(
        colorType === 2 || colorType === 6,
        "capture PNG must use RGB or RGBA pixels");
    } else if (type === "IDAT") {
      compressed.push(data);
    } else if (type === "IEND") {
      break;
    }
  }
  assert.ok(x >= 0 && x < width && y >= 0 && y < height);
  const encoded = inflateSync(Buffer.concat(compressed));
  const bytesPerPixel = colorType === 6 ? 4 : 3;
  const stride = width * bytesPerPixel;
  const decoded = Buffer.alloc(stride * height);
  let source = 0;
  for (let row = 0; row < height; row += 1) {
    const filter = encoded[source++];
    for (let column = 0; column < stride; column += 1) {
      const raw = encoded[source++];
      const destination = row * stride + column;
      const left = column >= bytesPerPixel
        ? decoded[destination - bytesPerPixel]
        : 0;
      const above = row > 0 ? decoded[destination - stride] : 0;
      const upperLeft = row > 0 && column >= bytesPerPixel
        ? decoded[destination - stride - bytesPerPixel]
        : 0;
      const prediction = [
        0,
        left,
        above,
        Math.floor((left + above) / 2),
        paeth(left, above, upperLeft),
      ][filter];
      assert.notEqual(prediction, undefined, `unsupported PNG filter ${filter}`);
      decoded[destination] = (raw + prediction) & 0xff;
    }
  }
  const pixel = y * stride + x * bytesPerPixel;
  const channels = [...decoded.subarray(pixel, pixel + bytesPerPixel)];
  if (bytesPerPixel === 3) channels.push(255);
  return channels;
}

// The browser `pulp tool install chrome-for-testing` installed, resolved the
// way the C++ capture backend resolves it (browser_discovery.cpp): the
// executable named by <PULP_HOME or ~/.pulp>/tools/chrome-for-testing/
// current.json, which must sit under <version>/<platform>/ inside that root.
function managedRoot(environment) {
  const home = environment.PULP_HOME
    || (environment.HOME ? path.join(environment.HOME, ".pulp") : "");
  return home ? path.join(home, "tools", "chrome-for-testing") : "";
}

// One managed install record, resolved only under <version>/<platform+suffix>/.
function managedRecord(root, name, suffix) {
  let record;
  try {
    record = JSON.parse(readFileSync(path.join(root, name), "utf8"));
  } catch {
    return null;
  }
  const { schema, version, platform, executable } = record ?? {};
  if (schema !== 1 || typeof version !== "string" || typeof platform !== "string"
      || typeof executable !== "string" || !executable || path.isAbsolute(executable)) {
    return null;
  }
  const parts = path.normalize(executable).split(path.sep);
  if (parts.length < 3 || parts[0] !== version || parts[1] !== platform + suffix
      || parts.includes("..")) {
    return null;
  }
  const candidate = path.join(root, executable);
  try {
    if (!statSync(candidate).isFile()) return null;
    const realRoot = realpathSync(root);
    if (!realpathSync(candidate).startsWith(realRoot + path.sep)) return null;
  } catch {
    return null;
  }
  return { version, platform, executable: candidate };
}

export function managedBrowser(environment = process.env) {
  const root = managedRoot(environment);
  if (!root) return "";
  return managedRecord(root, "current.json", "")?.executable ?? "";
}

// The chrome-headless-shell installed beside the managed browser, accepted
// only for the release and platform current.json names (browser_discovery.cpp).
export function managedHeadlessShell(environment = process.env) {
  const root = managedRoot(environment);
  if (!root) return "";
  const current = managedRecord(root, "current.json", "");
  const shell = managedRecord(root, "headless-shell.json", "-headless-shell");
  if (!current || !shell || shell.version !== current.version
      || shell.platform !== current.platform) {
    return "";
  }
  return shell.executable;
}

export function browserCandidates(environment = process.env) {
  // Match the product and documented CI selection contract. The required
  // macOS gate installs a pinned Chrome-for-Testing build here. An explicit
  // but inaccessible override must fail closed instead of silently exercising
  // whichever mutable system Chrome happens to be installed.
  if (environment.PULP_DESIGN_BROWSER)
    return [environment.PULP_DESIGN_BROWSER];
  // A CI lane that did not provision the pinned build must not fall through to
  // the runner image's mutable Chrome: that measures an unversioned browser,
  // and a hosted image's Chrome has hung the suite. Such a lane skips visibly.
  if (environment.GITHUB_ACTIONS === "true")
    return [];
  return [
    // Retain the test-only legacy override for local callers that already use
    // it when the canonical product setting is absent.
    environment.PULP_BROWSER,
    // The pinned build a developer installed, before any mutable system
    // browser, so a local run measures the same Chrome as the product. Its
    // headless shell comes first: captures are headless, and the shell cannot
    // stall on the window server the way the full browser can.
    managedHeadlessShell(environment),
    managedBrowser(environment),
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
    "/usr/bin/google-chrome",
    "/usr/bin/google-chrome-stable",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
  ].filter(Boolean);
}

export async function installedBrowser(environment = process.env) {
  const candidates = browserCandidates(environment);
  for (const candidate of candidates) {
    try {
      await access(candidate);
      return candidate;
    } catch {
      // Try the next conventional installation.
    }
  }
  return "";
}

// `layout.styles` rows are positional against the request order the snapshot
// records as `computedStyleNames`, and every value is a string-table index.
// Decoding through the recorded names is the only way to read a row without
// hardcoding a parallel property list that drifts the first time the capture
// collects one more property.
export function laidOutNodes(snapshot) {
  const strings = snapshot.strings;
  const names = snapshot.computedStyleNames;
  assert.ok(Array.isArray(names) && names.length > 0,
    "the snapshot must record the property request order");
  const document = snapshot.documents[0];
  const nodes = document.nodes;
  const layout = document.layout;
  const decode = (index) =>
    typeof index === "number" && index >= 0 && index < strings.length
      ? strings[index]
      : "";
  const attributesFor = (nodeIndex) => {
    const pairs = nodes.attributes?.[nodeIndex] ?? [];
    const result = {};
    for (let offset = 0; offset + 1 < pairs.length; offset += 2) {
      result[decode(pairs[offset])] = decode(pairs[offset + 1]);
    }
    return result;
  };
  const result = [];
  // A node can own more than one layout entry -- a box that also lays out an
  // inline text box contributes two, and a ::before with generated content is
  // the common case. The first entry is the node's own box; the capture keys
  // paint order the same way, so this reader must not diverge from it.
  const seen = new Set();
  for (let entry = 0; entry < layout.nodeIndex.length; entry++) {
    const nodeIndex = layout.nodeIndex[entry];
    if (seen.has(nodeIndex)) continue;
    seen.add(nodeIndex);
    const row = layout.styles?.[entry] ?? [];
    const style = {};
    names.forEach((name, position) => {
      style[name] = decode(row[position]);
    });
    result.push({
      node_index: nodeIndex,
      backend_node_id: nodes.backendNodeId?.[nodeIndex] ?? null,
      tag: decode(nodes.nodeName?.[nodeIndex]).toLowerCase(),
      attributes: attributesFor(nodeIndex),
      paint_order: layout.paintOrders?.[entry] ?? null,
      style,
    });
  }
  return result;
}
