#!/usr/bin/env node
// SPDX-License-Identifier: MIT
import { createHash } from "node:crypto";
import { mkdirSync, writeFileSync, writeSync } from "node:fs";
import {
  mkdir,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import path from "node:path";

import {
  authorizeInput,
  hostResolverRules,
  installNetworkGuard,
  maskSecretText,
  normalizeDeclaredHttpsOrigins,
  resolvePublicHttpsOrigins,
  sanitizeCaptureError,
  sanitizeSnapshot,
  serveAuthorizedRoot,
  serveDenyProxy,
} from "./security.mjs";
import {
  createBrowserCustody,
  createEmptyProfile,
  launchBrowser,
  pageTarget,
} from "./browser_process.mjs";
import {
  captureStableFrameWithHiddenPaint,
  captureStableScreenshot,
  disableMotion,
  freezeAndMeasureDocumentExtent,
  freezeMotion,
  horizonPresentationEncoding,
  installDynamicWorkTracker,
  MAX_LOGICAL_CAPTURE_DIMENSION,
  measureClippedControls,
  measureDocumentExtent,
  resumeDynamicTime,
  validateCaptureDimensions,
  waitForStable,
} from "./settle.mjs";
import {
  awaitExplicitReadiness,
  finalizeKnownRenderers,
  mergeRendererHooks,
} from "./renderers.mjs";
import {
  expandAuditedProviderDependencies,
} from "./network_dependencies.mjs";
import {
  COMPUTED_STYLES,
  evaluateSemantics,
} from "./semantics.mjs";
import {
  installCaptureHealthMonitor,
  verifyCaptureHealth,
} from "./health.mjs";
import { capturePageFontFaces, recordResponseStatuses } from "./font_faces.mjs";
import {
  createMainFrameNavigationGuard,
  executeInteractionPlan,
} from "./interaction_executor.mjs";
import { readInteractionPlan } from "./interaction_plan.mjs";
import {
  armCleanupDeadline,
  createCaptureProgress,
  pageAnswerLimitMs,
  pageLoss,
} from "./lifecycle.mjs";
import { evaluateDesignTokens } from "./tokens.mjs";
import { evaluateDocumentCanvas } from "./document_canvas.mjs";
import { evaluateFormControlTheme } from "./form_control_theme.mjs";
import { evaluatePlatformFonts } from "./platform_fonts.mjs";
import { buildMaterializedTextBindings } from "./materialized_text_bindings.mjs";
import { buildMaterializedLayoutBindings } from "./materialized_layout_bindings.mjs";
import { buildMaterializedPaintBindings } from "./materialized_paint_bindings.mjs";
import { buildMaterializedPseudoBindings } from "./materialized_pseudo_bindings.mjs";
import {
  normalizeMaterializedBindingDocument,
} from "../jsx-runtime/materialized_binding_contract.mjs";
import {
  materializedCoordinateSpaceFromQuad,
} from "./materialized_coordinate_space.mjs";
import {
  annotateCapturedVendorReferences,
  classifyTrustedCapturedVendorPayload,
} from "./vendor_payload.mjs";

function parseArguments(argv) {
  const command = argv[0] ?? "";
  const values = new Map();
  const flags = new Set();
  const multiValues = new Map();
  for (let index = 1; index < argv.length; index++) {
    const token = argv[index];
    if (!token.startsWith("--")) {
      throw new Error(`unexpected argument: ${token}`);
    }
    if (token === "--allow-network" || token === "--allow-browser-network" ||
        token === "--fit-authored-frame" ||
        token === "--omit-materialized-document") {
      flags.add(token === "--allow-browser-network" ? "--allow-network" : token);
      continue;
    }
    if (index + 1 >= argv.length) {
      throw new Error(`missing value for ${token}`);
    }
    const value = argv[++index];
    if (token === "--declared-network-origin") {
      const existing = multiValues.get(token) ?? [];
      existing.push(value);
      multiValues.set(token, existing);
    } else {
      values.set(token, value);
    }
  }
  return { command, values, flags, multiValues };
}

function required(values, name) {
  const value = values.get(name);
  if (!value) throw new Error(`missing required argument ${name}`);
  return value;
}

function positiveInteger(values, name, fallback) {
  const raw = values.get(name);
  if (raw === undefined) return fallback;
  const value = Number(raw);
  if (!Number.isInteger(value) || value <= 0) {
    throw new Error(`${name} must be a positive integer`);
  }
  return value;
}

function delay(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

// With the browser launched at the capture scale, Chromium applies that scale
// as zoom, and DOMSnapshot reports layout and text-box bounds and the content
// size in device pixels. Every other geometry source the capture reads (the
// snapshot's offset, client and scroll rects, DOM.getBoxModel, and anything
// measured in the page) stays in CSS pixels, and so does everything that
// consumes the snapshot. Divide the device-pixel fields back to CSS pixels.
function snapshotToCssPixels(snapshot, deviceScale) {
  if (!(deviceScale > 0) || deviceScale === 1) return snapshot;
  const scaleRects = (rects) => {
    if (!Array.isArray(rects)) return;
    for (const rect of rects)
      if (Array.isArray(rect))
        for (let i = 0; i < rect.length; i += 1) rect[i] /= deviceScale;
  };
  for (const document of snapshot?.documents ?? []) {
    scaleRects(document.layout?.bounds);
    scaleRects(document.textBoxes?.bounds);
    if (typeof document.contentWidth === "number") document.contentWidth /= deviceScale;
    if (typeof document.contentHeight === "number") document.contentHeight /= deviceScale;
  }
  return snapshot;
}

async function measureAuthoredFrame(cdp) {
  const evaluated = await cdp.call("Runtime.evaluate", {
    expression: `(() => {
      if (!document.body) return null;
      // A body-level style can be injected for origin correction. Select the
      // first child that occupies layout space, not firstElementChild.
      let element = null;
      for (const child of document.body.children) {
        const bounds = child.getBoundingClientRect();
        if (bounds.width > 0 && bounds.height > 0) {
          element = child;
          break;
        }
      }
      if (!element) return null;
      const bounds = element.getBoundingClientRect();
      // getBoundingClientRect() is expressed after ancestor transforms. Fit
      // discovery needs the authored layout box so a fixed design surface
      // scaled into the seed viewport is not mistaken for a smaller design.
      // Keep the transformed bounds above as the capture-space geometry; the
      // intrinsic dimensions are used only to choose and verify the viewport.
      const authoredWidth = Number(element.offsetWidth);
      const authoredHeight = Number(element.offsetHeight);
      return {
        x: bounds.left + window.scrollX,
        y: bounds.top + window.scrollY,
        width: bounds.width,
        height: bounds.height,
        authoredWidth: authoredWidth > 0 ? authoredWidth : bounds.width,
        authoredHeight: authoredHeight > 0 ? authoredHeight : bounds.height,
      };
    })()`,
    returnByValue: true,
  });
  const frame = evaluated.result?.value;
  if (!frame || ![frame.x, frame.y, frame.width, frame.height,
    frame.authoredWidth, frame.authoredHeight].every(Number.isFinite) ||
      frame.width <= 0 || frame.height <= 0 ||
      frame.authoredWidth <= 0 || frame.authoredHeight <= 0) {
    return null;
  }
  return frame;
}

function verifyAuthoredViewport(frame, target) {
  if (Math.ceil(frame.authoredWidth) !== target.width ||
      Math.ceil(frame.authoredHeight) !== target.height) {
    const error = new Error(
      `authored frame changed from ${target.width}x${target.height} to ` +
      `${frame.authoredWidth}x${frame.authoredHeight} after one same-target reload`);
    error.code = "capture-authored-viewport-nonconvergent";
    throw error;
  }
  const epsilon = 0.01;
  if (frame.x < -epsilon || frame.y < -epsilon ||
      frame.x + frame.width > target.width + epsilon ||
      frame.y + frame.height > target.height + epsilon) {
    const error = new Error(
      `authored frame (${frame.x}, ${frame.y}, ${frame.width}, ` +
      `${frame.height}) is not contained by derived viewport ` +
      `${target.width}x${target.height}`);
    error.code = "capture-authored-frame-not-contained";
    throw error;
  }
}

async function setCaptureViewport(cdp, width, height, dpr) {
  await cdp.call("Emulation.setDeviceMetricsOverride", {
    width,
    height,
    deviceScaleFactor: dpr,
    mobile: false,
    screenWidth: width,
    screenHeight: height,
  });
}

function authoredFrameUnavailable(message) {
  const error = new Error(message);
  error.code = "capture-authored-frame-unavailable";
  return error;
}

// The width correction grows the viewport so content the viewport centres is
// re-centred inside it. Three cases can survive it, and only one has a width
// that would help: content anchored left of the origin never moves; raw bounds
// from a descendant clipped by an overflow ancestor may describe no painted
// pixels at all; and a layout whose own width tracks the viewport moves the
// edge the correction was chasing and can still resolve at an authored width.
// Naming a width as the sole remedy sent callers of the first two kinds round
// a loop that could not terminate, so report every known cause rather than
// asserting the one that happens to carry a fix.
function negativeLeftOverflowError(left, pinnedWidth) {
  const attempt = pinnedWidth === undefined
    ? "one bounded viewport correction"
    : `a pinned ${pinnedWidth}px viewport width`;
  const remedy = pinnedWidth === undefined
    ? "Pass --width with the authored width if the layout resolves at one " +
      "specific viewport width."
    : `The layout does not resolve at ${pinnedWidth}px; another --width may ` +
      "still resolve it, but no width recovers anchored content.";
  const error = new Error(
    `content still begins at x=${left}px after ${attempt}. The extent may ` +
    "include a descendant whose overflow-hidden ancestor clips those pixels, " +
    "or something anchors content left of the document origin (an absolutely positioned " +
    "element at a negative left, position: fixed, or a negative margin on " +
    "<html>), which no viewport width moves, or the layout's own width " +
    `tracks the viewport, so widening chases itself. ${remedy}`);
  error.code = "capture-negative-overflow";
  return error;
}

function exitAfterCleanupDeadline(expiry, outputDir, browser) {
  const diagnostic = {
    schema: "pulp-browser-capture-error-v1",
    code: "browser-capture-timeout",
    phase: expiry.phase,
    message: `browser capture timed out; ${expiry.summary}`,
    ...(browser ? { browser } : {}),
  };
  if (outputDir) {
    try {
      mkdirSync(outputDir, { recursive: true });
      writeFileSync(
        path.join(outputDir, "capture-error.json"), serializeJson(diagnostic));
    } catch {
      // stderr below remains the authoritative error channel.
    }
  }
  try {
    writeSync(
      process.stderr.fd, `${diagnostic.code}: ${diagnostic.message}\n`);
  } catch {
    // The parent still sees exit 124 if its stderr pipe has already closed.
  }
  process.exit(124);
}

// The resolved browser identity belongs in every capture record, including the
// records of captures that never produce an envelope. Browser behaviour around
// screenshots and virtual time changes between Chromium releases, so a failure
// report that does not name the browser cannot be triaged.
function canonicalBrowserProduct(product) {
  const value = String(product ?? "").trim();
  const matches = (alias) => value.startsWith(alias) &&
    (value.length === alias.length || value[alias.length] === " " ||
     value[alias.length] === "/");
  if (matches("Google Chrome") || matches("Google Chrome for Testing") ||
      matches("Chrome for Testing") || matches("Chrome")) {
    return "Chrome";
  }
  return value;
}

function reportBrowser(version) {
  const product = String(version?.product ?? "");
  const [name, release] = product.split("/");
  const browser = {
    product: canonicalBrowserProduct(name || "Chromium"),
    version: release || "",
    protocol_version: version?.protocolVersion ?? "",
    build_hash: version?.revision ?? "",
  };
  try {
    writeSync(
      process.stderr.fd,
      `[browser-capture] browser=${browser.product}/${browser.version} ` +
      `protocol=${browser.protocol_version} ` +
      `build=${browser.build_hash}\n`);
  } catch {
    // A closed stderr pipe must not fail an otherwise healthy capture.
  }
  return browser;
}

function withTimeout(promise, milliseconds, label) {
  let timer;
  return Promise.race([
    promise,
    new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error(
        `${label} timed out after ${milliseconds}ms`)), milliseconds);
    }),
  ]).finally(() => clearTimeout(timer));
}

// Speaks CDP over the browser's debugging pipe. Commands go to the attached
// page session unless a caller names another session.
class Cdp {
  constructor(pipe, timeoutMs, progress = createCaptureProgress()) {
    this.pipe = pipe;
    this.sessionId = undefined;
    this.timeoutMs = timeoutMs;
    this.progress = progress;
    this.nextId = 1;
    this.pending = new Map();
    this.listeners = new Map();
  }

  async open() {
    this.pipe.onMessage((data) => {
      let message;
      try {
        message = JSON.parse(data);
      } catch {
        return;
      }
      if (message.id) {
        const pending = this.pending.get(message.id);
        if (!pending) return;
        this.pending.delete(message.id);
        clearTimeout(pending.timer);
        // A protocol error is still a completed round trip: the browser
        // answered. Only an abandoned call leaves the step uncompleted.
        pending.settle();
        if (message.error) {
          pending.reject(new Error(
            `${pending.method}: ${message.error.message}`));
        } else {
          pending.resolve(message.result);
        }
        return;
      }
      // Browser-session events carry no sessionId. Listeners here handle the
      // page session and the child sessions it auto-attaches, nothing else.
      if (!message.sessionId) return;
      for (const listener of this.listeners.get(message.method) ?? []) {
        Promise.resolve(listener(message.params ?? {})).catch(() => {});
      }
    });
    this.pipe.onClose(() => {
      for (const pending of this.pending.values()) {
        clearTimeout(pending.timer);
        pending.settle(false);
        pending.reject(new Error("CDP pipe closed"));
      }
      this.pending.clear();
    });
  }

  async attachToPage() {
    const target = await pageTarget(
      (method, params) => this.call(method, params, null), this.timeoutMs);
    const { sessionId } = await this.call(
      "Target.attachToTarget", { targetId: target.targetId, flatten: true }, null);
    this.sessionId = sessionId;
  }

  // `sessionId` defaults to the attached page; null addresses the browser.
  call(method, params = {}, sessionId = this.sessionId) {
    const id = this.nextId++;
    const settle = this.progress.begin(method);
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        settle(false);
        reject(new Error(`${method} timed out`));
      }, this.timeoutMs);
      this.pending.set(id, { resolve, reject, settle, timer, method });
      try {
        this.pipe.send(JSON.stringify({
          id,
          method,
          params,
          ...(sessionId ? { sessionId } : {}),
        }));
      } catch (error) {
        this.pending.delete(id);
        clearTimeout(timer);
        settle(false);
        reject(error);
      }
    });
  }

  on(method, listener) {
    const listeners = this.listeners.get(method) ?? [];
    listeners.push(listener);
    this.listeners.set(method, listeners);
  }

  waitFor(method) {
    return withTimeout(new Promise((resolve) => {
      const listener = (params) => {
        const listeners = this.listeners.get(method) ?? [];
        this.listeners.set(method, listeners.filter((item) => item !== listener));
        resolve(params);
      };
      this.on(method, listener);
    }), this.timeoutMs, method);
  }

  close() {
    this.pipe.close();
  }
}

function sha256(bytes) {
  return createHash("sha256").update(bytes).digest("hex");
}

function pngDimensions(bytes) {
  if (bytes.length < 24 ||
      bytes.subarray(1, 4).toString("ascii") !== "PNG") {
    throw new Error("browser screenshot is not a PNG");
  }
  return {
    width: bytes.readUInt32BE(16),
    height: bytes.readUInt32BE(20),
  };
}

const MAX_CAPTURED_CANVASES = 32;
const MAX_CAPTURED_CANVAS_PIXELS = 64 * 1024 * 1024;

function capturedCanvasNodes(snapshot) {
  const document = snapshot.documents?.[0];
  const nodes = document?.nodes;
  const strings = snapshot.strings ?? [];
  if (!nodes) return [];

  const canvases = [];
  const seenBackendNodeIds = new Set();
  for (let index = 0; index < (nodes.nodeName?.length ?? 0); index++) {
    const tag = String(strings[nodes.nodeName[index]] ?? "").toLowerCase();
    if (tag !== "canvas") continue;
    const backendNodeId = nodes.backendNodeId?.[index];
    if (!Number.isInteger(backendNodeId) || backendNodeId <= 0) continue;
    if (seenBackendNodeIds.has(backendNodeId)) {
      throw new Error(
        `browser capture found duplicate canvas backend node ${backendNodeId}`);
    }
    seenBackendNodeIds.add(backendNodeId);
    let pulpId = '';
    const attributes = nodes.attributes?.[index] ?? [];
    for (let attr = 0; attr + 1 < attributes.length; attr += 2) {
      const name = String(strings[attributes[attr]] ?? '').toLowerCase();
      if (name !== 'data-pulp-id') continue;
      pulpId = String(strings[attributes[attr + 1]] ?? '');
      break;
    }
    canvases.push({ backendNodeId, pulpId });
  }
  if (canvases.length > MAX_CAPTURED_CANVASES) {
    throw new Error(
      `browser capture found ${canvases.length} canvases; maximum is ` +
      `${MAX_CAPTURED_CANVASES}`);
  }
  return canvases;
}

// Read a canvas's raster only when the backing-store dimensions are within the
// remaining capture budget. This is used around captureBeyondViewport: Chrome
// may dispatch a resize while producing that screenshot, and a page resize
// handler can clear a canvas after the accepted frame has already been chosen.
// Keeping the check outside the screenshot path makes that mutation fail closed
// instead of publishing a plausible but incomplete browser.png.
async function readCanvasRasterSignature(cdp, backendNodeId, pixelBudget) {
  const resolved = await cdp.call("DOM.resolveNode", { backendNodeId });
  const objectId = resolved.object?.objectId;
  if (!objectId) {
    throw new Error(`could not resolve canvas backend node ${backendNodeId}`);
  }
  try {
    const measured = await cdp.call("Runtime.callFunctionOn", {
      objectId,
      functionDeclaration: `function() {
        if (!(this instanceof HTMLCanvasElement))
          throw new Error('resolved node is not a canvas');
        return { width: this.width, height: this.height };
      }`,
      returnByValue: true,
    });
    const width = Number(measured.result?.value?.width);
    const height = Number(measured.result?.value?.height);
    const pixels = width * height;
    if (!Number.isInteger(width) || !Number.isInteger(height) ||
        width <= 0 || height <= 0 || !Number.isSafeInteger(pixels)) {
      throw new Error(`canvas backend node ${backendNodeId} has invalid size`);
    }
    if (pixels > pixelBudget) {
      throw new Error(
        `captured canvas pixels exceed ${MAX_CAPTURED_CANVAS_PIXELS}`);
    }
    const encoded = await cdp.call("Runtime.callFunctionOn", {
      objectId,
      functionDeclaration: `function() {
        if (!(this instanceof HTMLCanvasElement))
          throw new Error('resolved node is not a canvas');
        return this.toDataURL('image/png');
      }`,
      returnByValue: true,
    });
    const dataUrl = String(encoded.result?.value ?? "");
    const prefix = "data:image/png;base64,";
    if (!dataUrl.startsWith(prefix)) {
      throw new Error(`canvas backend node ${backendNodeId} did not produce PNG`);
    }
    const pixelsRead = await cdp.call("Runtime.callFunctionOn", {
      objectId,
      functionDeclaration: `function() {
        const context = this.getContext('2d');
        if (!context) return { nonzero: null };
        const data = context.getImageData(0, 0, this.width, this.height).data;
        let nonzero = 0;
        for (let index = 3; index < data.length; index += 4) {
          if (data[index] > 8) nonzero++;
        }
        return { nonzero };
      }`,
      returnByValue: true,
    });
    return {
      backendNodeId,
      width,
      height,
      pixels,
      sha256: sha256(Buffer.from(dataUrl.slice(prefix.length), "base64")),
      nonzero: Number.isSafeInteger(pixelsRead.result?.value?.nonzero)
        ? pixelsRead.result.value.nonzero : null,
    };
  } finally {
    await cdp.call("Runtime.releaseObject", { objectId }).catch(() => {});
  }
}

async function captureCanvasRasterSignatures(cdp, snapshot) {
  const canvases = capturedCanvasNodes(snapshot);
  const signatures = [];
  let totalPixels = 0;
  for (const { backendNodeId } of canvases) {
    const signature = await readCanvasRasterSignature(
      cdp, backendNodeId, MAX_CAPTURED_CANVAS_PIXELS - totalPixels);
    totalPixels += signature.pixels;
    signatures.push(signature);
  }
  return signatures;
}

async function verifyCanvasRasterSignatures(
  cdp, signatures, { allowDeterministicRepaint = false } = {}) {
  let totalPixels = 0;
  for (const expected of signatures) {
    let actual;
    try {
      actual = await readCanvasRasterSignature(
        cdp, expected.backendNodeId,
        MAX_CAPTURED_CANVAS_PIXELS - totalPixels);
    } catch (cause) {
      const error = new Error(
        `captureBeyondViewport could not verify canvas backend node ` +
        `${expected.backendNodeId} after capturing overflow content: ` +
        `${cause.message}; refusing to publish incomplete canvas evidence`);
      error.code = "capture-canvas-overflow-resize";
      throw error;
    }
    totalPixels += actual.pixels;
    if (actual.width === expected.width && actual.height === expected.height &&
        actual.sha256 === expected.sha256) continue;
    if (allowDeterministicRepaint && expected.nonzero > 0 && actual.nonzero > 0)
      continue;
    const error = new Error(
      `captureBeyondViewport changed canvas backend node ` +
      `${expected.backendNodeId} while capturing overflow content ` +
      `(before ${expected.width}x${expected.height}/${expected.sha256}, ` +
      `after ${actual.width}x${actual.height}/${actual.sha256}); ` +
      "refusing to publish incomplete canvas evidence");
    error.code = "capture-canvas-overflow-resize";
    throw error;
  }
}

async function captureCanvasAssets(
  cdp, snapshot, screenshotOptions, presentationEncoding) {
  const canvases = capturedCanvasNodes(snapshot);

  const assets = [];
  let totalPixels = 0;
  for (const { backendNodeId, pulpId } of canvases) {
    const resolved = await cdp.call("DOM.resolveNode", { backendNodeId });
    const objectId = resolved.object?.objectId;
    if (!objectId) {
      throw new Error(`could not resolve canvas backend node ${backendNodeId}`);
    }
    try {
      // Inspect the backing-store dimensions before asking Chromium to encode
      // anything.  A malicious or accidental enormous canvas must fail before
      // toDataURL can allocate its unbounded intermediate PNG/base64 buffers.
      const measured = await cdp.call("Runtime.callFunctionOn", {
        objectId,
        functionDeclaration: `function() {
          if (!(this instanceof HTMLCanvasElement))
            throw new Error('resolved node is not a canvas');
          const r = this.getBoundingClientRect();
          return {
            width: this.width, height: this.height,
            bounds: {
              left: r.left + window.scrollX,
              top: r.top + window.scrollY,
              width: r.width,
              height: r.height
            }
          };
        }`,
        returnByValue: true,
      });
      const width = Number(measured.result?.value?.width);
      const height = Number(measured.result?.value?.height);
      const pixels = width * height;
      if (!Number.isInteger(width) || !Number.isInteger(height) ||
          width <= 0 || height <= 0 || !Number.isSafeInteger(pixels)) {
        throw new Error(`canvas backend node ${backendNodeId} has invalid size`);
      }
      totalPixels += pixels;
      if (!Number.isSafeInteger(totalPixels) ||
          totalPixels > MAX_CAPTURED_CANVAS_PIXELS) {
        throw new Error(
          `captured canvas pixels exceed ${MAX_CAPTURED_CANVAS_PIXELS}`);
      }

      // Capture the browser-composited canvas in final viewport coordinates,
      // rather than serializing its untransformed backing store. CSS may scale
      // or translate a high-DPI canvas (Spectr's fixed design viewport does
      // both); a raw toDataURL plane cannot be overlaid at 1:1 and therefore
      // cannot reconstruct the accepted Chromium frame.
      await cdp.call("Runtime.callFunctionOn", {
        objectId,
        functionDeclaration: `async function() {
          if (globalThis.__pulpCanvasIsolationRestore)
            throw new Error('canvas isolation is already active');
          const rect = this.getBoundingClientRect();
          const body = document.body;
          const root = document.documentElement;
          const roots = [document.documentElement, document.body].filter(Boolean);
          const backgrounds = roots.map(element => ({
            element,
            value: element.style.getPropertyValue('background'),
            priority: element.style.getPropertyPriority('background')
          }));
          const bodyVisibility = body ? {
            value: body.style.getPropertyValue('visibility'),
            priority: body.style.getPropertyPriority('visibility')
          } : null;
          if (body) body.style.setProperty('visibility', 'hidden', 'important');
          for (const item of backgrounds)
            item.element.style.setProperty('background', 'transparent', 'important');
          // Chromium draws a canvas bitmap into the element's CONTENT box;
          // the border and padding around it belong to the element's own box
          // paint. Placing the overlay on the border box would stretch the
          // bitmap across the border and shift every stroke inward.
          const computed = getComputedStyle(this);
          const px = name => parseFloat(computed.getPropertyValue(name)) || 0;
          const insetLeft = px('border-left-width') + px('padding-left');
          const insetTop = px('border-top-width') + px('padding-top');
          const insetRight = px('border-right-width') + px('padding-right');
          const insetBottom = px('border-bottom-width') + px('padding-bottom');
          const overlay = document.createElement('img');
          overlay.src = this.toDataURL('image/png');
          overlay.style.cssText = [
            'position:absolute', 'display:block', 'visibility:visible',
            'pointer-events:none', 'margin:0', 'padding:0', 'border:0',
            'max-width:none', 'max-height:none', 'object-fit:fill',
            'left:' + (rect.left + window.scrollX + insetLeft) + 'px',
            'top:' + (rect.top + window.scrollY + insetTop) + 'px',
            'width:' + Math.max(0, rect.width - insetLeft - insetRight) + 'px',
            'height:' + Math.max(0, rect.height - insetTop - insetBottom) + 'px'
          ].join(';');
          root.appendChild(overlay);
          globalThis.__pulpCanvasIsolationRestore = {
            overlay, body, bodyVisibility, backgrounds
          };
          if (typeof overlay.decode === 'function') await overlay.decode();
          return true;
        }`,
        awaitPromise: true,
        returnByValue: true,
      });
      await cdp.call("Emulation.setDefaultBackgroundColorOverride", {
        color: { r: 0, g: 0, b: 0, a: 0 },
      });
      const bytes = await captureStableScreenshot(cdp, {
        ...screenshotOptions,
      }, 6, 16, 2, presentationEncoding);
      if (!bytes) throw new Error(
        `canvas backend node ${backendNodeId} did not present a stable isolated frame`);
      const dimensions = pngDimensions(bytes);
      assets.push({
        id: `canvas:${backendNodeId}`,
        kind: "canvas-snapshot",
        mime_type: "image/png",
        path: `canvas-${backendNodeId}.png`,
        sha256: sha256(bytes),
        width_px: dimensions.width,
        height_px: dimensions.height,
        backend_node_id: backendNodeId,
        ...(pulpId ? { pulp_id: pulpId } : {}),
        bounds: {
          left: Number(measured.result?.value?.bounds?.left ?? 0),
          top: Number(measured.result?.value?.bounds?.top ?? 0),
          width: Number(measured.result?.value?.bounds?.width ?? 0),
          height: Number(measured.result?.value?.bounds?.height ?? 0),
        },
        bytes,
      });
    } finally {
      await cdp.call("Emulation.setDefaultBackgroundColorOverride", {})
        .catch(() => {});
      await cdp.call("Runtime.evaluate", {
        expression: `(() => {
          const restore = globalThis.__pulpCanvasIsolationRestore;
          if (!restore) return false;
          restore.overlay?.remove();
          if (restore.body && restore.bodyVisibility?.value)
            restore.body.style.setProperty('visibility',
              restore.bodyVisibility.value,
              restore.bodyVisibility.priority || '');
          else restore.body?.style.removeProperty('visibility');
          for (const item of restore.backgrounds) {
            if (item.value) item.element.style.setProperty(
              'background', item.value, item.priority || '');
            else item.element.style.removeProperty('background');
          }
          delete globalThis.__pulpCanvasIsolationRestore;
          return true;
        })()`,
        returnByValue: true,
      }).catch(() => {});
      await cdp.call("Runtime.releaseObject", { objectId }).catch(() => {});
    }
  }
  return assets;
}

async function deriveCanvasCompositionEvidence(cdp, browserBytes, chromeBytes) {
  const browserUrl = `data:image/png;base64,${browserBytes.toString("base64")}`;
  const chromeUrl = `data:image/png;base64,${chromeBytes.toString("base64")}`;
  const result = await cdp.call("Runtime.evaluate", {
    expression: `(async () => {
      const load = async (url) => {
        const image = new Image();
        image.src = url;
        if (typeof image.decode === 'function') await image.decode();
        else await new Promise((resolve, reject) => {
          image.onload = resolve;
          image.onerror = reject;
        });
        return image;
      };
      const [browser, chrome] = await Promise.all([
        load(${JSON.stringify(browserUrl)}),
        load(${JSON.stringify(chromeUrl)})
      ]);
      if (browser.naturalWidth !== chrome.naturalWidth ||
          browser.naturalHeight !== chrome.naturalHeight)
        throw new Error('browser and chrome evidence extents differ');
      const width = browser.naturalWidth;
      const height = browser.naturalHeight;
      const read = (image) => {
        const canvas = document.createElement('canvas');
        canvas.width = width;
        canvas.height = height;
        const context = canvas.getContext('2d', {
          alpha: true, willReadFrequently: true
        });
        if (!context) throw new Error('could not create evidence canvas');
        context.drawImage(image, 0, 0);
        return context.getImageData(0, 0, width, height);
      };
      const accepted = read(browser);
      const withoutCanvases = read(chrome);
      const output = new ImageData(width, height);
      let changedPixels = 0;
      for (let pixel = 0; pixel < accepted.data.length; pixel += 4) {
        if (accepted.data[pixel] === withoutCanvases.data[pixel] &&
            accepted.data[pixel + 1] === withoutCanvases.data[pixel + 1] &&
            accepted.data[pixel + 2] === withoutCanvases.data[pixel + 2])
          continue;
        output.data[pixel] = accepted.data[pixel];
        output.data[pixel + 1] = accepted.data[pixel + 1];
        output.data[pixel + 2] = accepted.data[pixel + 2];
        output.data[pixel + 3] = 255;
        changedPixels++;
      }
      const canvas = document.createElement('canvas');
      canvas.width = width;
      canvas.height = height;
      const context = canvas.getContext('2d', { alpha: true });
      if (!context) throw new Error('could not encode evidence canvas');
      context.putImageData(output, 0, 0);
      return { dataUrl: canvas.toDataURL('image/png'), changedPixels };
    })()`,
    awaitPromise: true,
    returnByValue: true,
  });
  const value = result.result?.value;
  const prefix = "data:image/png;base64,";
  if (!value || !Number.isSafeInteger(value.changedPixels) ||
      value.changedPixels < 0 ||
      typeof value.dataUrl !== "string" ||
      !value.dataUrl.startsWith(prefix)) {
    throw new Error("browser did not produce valid canvas composition evidence");
  }
  return {
    bytes: Buffer.from(value.dataUrl.slice(prefix.length), "base64"),
    changedPixels: value.changedPixels,
  };
}

function serializeJson(value) {
  return `${JSON.stringify(value, null, 2)}\n`;
}

async function writeJson(file, value) {
  await writeFile(file, serializeJson(value));
}

async function configurePage(cdp, width, height, dpr) {
  await Promise.all([
    cdp.call("Page.enable"),
    cdp.call("Runtime.enable"),
    cdp.call("Log.enable"),
    cdp.call("DOMSnapshot.enable"),
    cdp.call("Network.enable"),
  ]);
  await cdp.call("Emulation.setDeviceMetricsOverride", {
    width,
    height,
    deviceScaleFactor: dpr,
    mobile: false,
    screenWidth: width,
    screenHeight: height,
  });
  await cdp.call("Emulation.setLocaleOverride", { locale: "en-US" });
  await cdp.call("Emulation.setTimezoneOverride", { timezoneId: "UTC" });
  await cdp.call("Emulation.setEmulatedMedia", {
    media: "screen",
    features: [
      { name: "prefers-color-scheme", value: "light" },
      { name: "prefers-reduced-motion", value: "no-preference" },
    ],
  });
  await cdp.call("Page.addScriptToEvaluateOnNewDocument", {
    source: `(() => {
      globalThis.__pulpCaptureMutationEpoch = 0;
      globalThis.__pulpCaptureMutationObserver = new MutationObserver(() => {
        globalThis.__pulpCaptureMutationEpoch += 1;
      });
      globalThis.__pulpCaptureMutationObserver.observe(document, {
        attributes: true,
        characterData: true,
        childList: true,
        subtree: true
      });
    })()`,
  });
  await cdp.call("Page.addScriptToEvaluateOnNewDocument", {
    source: `(() => {
      // Capture the executable document at the browser loader's own handoff:
      // after product adapters have patched the source, but before React has
      // mounted into it.  A post-render outerHTML snapshot loses closures and
      // canvas programs; the DOMParser input retains the exact scripts that
      // produced the accepted Chromium frame.
      const parser = DOMParser.prototype.parseFromString;
      const replaceWith = Element.prototype.replaceWith;
      const createObjectURL = URL.createObjectURL.bind(URL);
      const blobs = new Map();
      const parsedDocuments = new WeakMap();
      globalThis.__pulpMaterializedDocument = null;
      globalThis.__pulpMaterializedBlobs = blobs;
      URL.createObjectURL = function(blob) {
        const url = createObjectURL(blob);
        if (blob instanceof Blob) blobs.set(url, blob);
        return url;
      };
      DOMParser.prototype.parseFromString = function(source, type) {
        const parsed = parser.call(this, source, type);
        if (String(type).toLowerCase() === 'text/html' && parsed?.documentElement) {
          parsedDocuments.set(parsed.documentElement, {
            html: String(source),
            mime_type: 'text/html'
          });
        }
        return parsed;
      };
      Element.prototype.replaceWith = function(...replacements) {
        // A loader may parse helpers, SVG fragments, or sanitization probes
        // after constructing its executable document.  The last DOMParser
        // call is therefore not an authority boundary.  Commit only the
        // parsed root that actually replaces the live document root.
        if (this === document.documentElement) {
          const installed = replacements.find((replacement) =>
            replacement && parsedDocuments.has(replacement));
          if (installed) {
            globalThis.__pulpMaterializedDocument =
              parsedDocuments.get(installed);
          }
        }
        return replaceWith.apply(this, replacements);
      };
    })()`,
  });
  try {
    await cdp.call("Browser.setDownloadBehavior", { behavior: "deny" });
  } catch {
    // Older compatible CDP builds may expose the command only on the browser
    // target. Headless download UI is still absent and navigation stays guarded.
  }
}

function capturedAttribute(openTag, wanted) {
  let i = openTag.toLowerCase().indexOf('script') + 6;
  while (i < openTag.length) {
    while (/\s/.test(openTag[i])) ++i;
    if (i >= openTag.length || openTag[i] === '>' || openTag[i] === '/') break;
    const start = i;
    while (i < openTag.length && !/[\s=/>]/.test(openTag[i])) ++i;
    const name = openTag.slice(start, i).toLowerCase();
    while (/\s/.test(openTag[i])) ++i;
    let value = '';
    if (openTag[i] === '=') {
      ++i;
      while (/\s/.test(openTag[i])) ++i;
      const quote = openTag[i] === '"' || openTag[i] === "'" ? openTag[i++] : '';
      const valueStart = i;
      if (quote) while (i < openTag.length && openTag[i] !== quote) ++i;
      else while (i < openTag.length && !/[\s>]/.test(openTag[i])) ++i;
      value = openTag.slice(valueStart, i);
      if (quote && openTag[i] === quote) ++i;
    }
    if (name === wanted) return value;
  }
  return undefined;
}

async function captureMaterializedDocument(cdp) {
  const metadata = await cdp.call("Runtime.evaluate", {
    expression: `(async () => {
      const document = globalThis.__pulpMaterializedDocument;
      if (!document || typeof document.html !== 'string') return null;
      const urls = [...document.html.matchAll(/blob:[^\\s"'<>\\)]+/g)]
        .map((match) => match[0]);
      const unique = [...new Set(urls)];
      if (unique.length > 256) {
        throw new Error('materialized document references too many blob assets');
      }
      const assets = [];
      let total = 0;
      for (const url of unique) {
        const blob = globalThis.__pulpMaterializedBlobs?.get(url);
        if (!(blob instanceof Blob)) {
          throw new Error('materialized blob was not captured: ' + url);
        }
        const bytes = new Uint8Array(await blob.arrayBuffer());
        total += bytes.byteLength;
        if (total > 64 * 1024 * 1024) {
          throw new Error('materialized blob assets exceed 64 MiB');
        }
        assets.push({
          url,
          mime_type: blob.type || 'application/octet-stream',
          byte_length: bytes.byteLength
        });
      }
      return {
        schema: 'pulp-materialized-browser-document-v2',
        version: 2,
        html: document.html,
        mime_type: document.mime_type,
        assets
      };
    })()`,
    awaitPromise: true,
    returnByValue: true,
  });
  const materialized = metadata.result?.value ?? null;
  if (!materialized) return null;

  // Parse only bounded @font-face declarations from the already-captured
  // durable HTML. Keeping this outside Runtime.evaluate avoids realm and
  // template-escape differences when Claude replaces the live document with
  // one produced by DOMParser.
  const fontBindings = [];
  for (const style of materialized.html.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/gi)) {
    for (const face of style[1].matchAll(/@font-face\s*\{([^}]*)\}/gi)) {
      const read = (name) => {
        const match = face[1].match(new RegExp(
          `(?:^|;)\\s*${name}\\s*:\\s*([^;}]*)`, "i"));
        return match ? match[1].trim() : "";
      };
      const family = read("font-family").replace(/^(['"])(.*)\1$/, "$2");
      const source = read("src");
      const match = source.match(/url\((?:['"])?(blob:[^)'"\s]+)(?:['"])?\)/);
      if (!family || !match) continue;
      fontBindings.push({ family, url: match[1],
        weight: read("font-weight") || "normal",
        style: read("font-style") || "normal",
        unicode_range: read("unicode-range") });
      if (fontBindings.length > 256) {
        throw new Error("materialized document contains too many font bindings");
      }
    }
  }
  materialized.font_bindings = fontBindings;

  // Production bundles include Babel/React/font payloads. Returning them all
  // in one Runtime.evaluate result can exceed Chrome's DevTools message
  // budget and close the connection without a protocol error. Read
  // each bounded blob independently and assemble the durable sidecar here.
  for (let index = 0; index < materialized.assets.length; index += 1) {
    const payload = await cdp.call("Runtime.evaluate", {
      expression: `(async () => {
        const item = [...globalThis.__pulpMaterializedDocument.html
          .matchAll(/blob:[^\\s"'<>\\)]+/g)].map((m) => m[0]);
        const url = [...new Set(item)][${index}];
        const blob = globalThis.__pulpMaterializedBlobs.get(url);
        const bytes = new Uint8Array(await blob.arrayBuffer());
        let binary = '';
        for (let offset = 0; offset < bytes.length; offset += 0x8000) {
          binary += String.fromCharCode(...bytes.subarray(offset, offset + 0x8000));
        }
        return btoa(binary);
      })()`,
      awaitPromise: true,
      returnByValue: true,
    });
    const dataBase64 = payload.result?.value;
    if (typeof dataBase64 !== "string") {
      throw new Error(`materialized blob ${index} did not return bytes`);
    }
    materialized.assets[index].data_base64 = dataBase64;
    const bytes = Buffer.from(dataBase64, "base64");
    if (bytes.length !== materialized.assets[index].byte_length) {
      throw new Error(`materialized blob ${index} length changed during capture`);
    }
    materialized.assets[index].sha256 = sha256(bytes);
    // Record vendor classification as capture metadata. The canonicalizer
    // consumes this explicit role; it never guesses from arbitrary authored
    // asset text. A vendor must be an empty script reference in the captured
    // executable document and match the complete, known signature.
    const asset = materialized.assets[index];
    const scriptRefs = [];
    const lowerHtml = materialized.html.toLowerCase();
    let cursor = 0;
    while (cursor < materialized.html.length) {
      const start = lowerHtml.indexOf("<script", cursor);
      if (start < 0) break;
      const boundary = lowerHtml[start + 7];
      if (boundary && !/[\s/>]/.test(boundary)) {
        cursor = start + 7;
        continue;
      }
      let openEnd = start + 7;
      let quote = "";
      for (; openEnd < materialized.html.length; ++openEnd) {
        const ch = materialized.html[openEnd];
        if (quote) { if (ch === quote) quote = ""; }
        else if (ch === "\"" || ch === "'") quote = ch;
        else if (ch === ">") break;
      }
      if (openEnd >= materialized.html.length) break;
      const openTag = materialized.html.slice(start, openEnd + 1);
      const close = lowerHtml.indexOf("</script", openEnd + 1);
      const src = capturedAttribute(openTag, 'src');
      if (src !== undefined && close >= 0) {
        if (src === asset.url) {
          scriptRefs.push({
            empty: materialized.html.slice(openEnd + 1, close).trim() === "",
            vendor: capturedAttribute(openTag, 'data-pulp-vendor') || '',
          });
        }
      }
      cursor = close >= 0 ? close + 8 : openEnd + 1;
    }
    const emptyScript = scriptRefs.length > 0 && scriptRefs.every((ref) => ref.empty);
    const javascriptMime = /^(?:text|application)\/javascript(?:\s*;|$)/i.test(asset.mime_type);
    const trustedVendor = javascriptMime
      ? classifyTrustedCapturedVendorPayload(
        Buffer.from(dataBase64, "base64").toString("utf8"))
      : "";
    if (emptyScript && trustedVendor &&
        scriptRefs.every((ref) => !ref.vendor || ref.vendor === trustedVendor)) {
      // Normal browser loaders omit capture metadata.  Once the exact
      // allowlisted bytes are known, emit the marker ourselves so the
      // canonicalizer can remove only this capture-owned vendor asset.
      materialized.html = annotateCapturedVendorReferences(
        materialized.html, asset.url, trustedVendor);
      asset.vendor_kind = trustedVendor;
    }
  }

  // Blob URLs are realm-scoped and typically contain a fresh UUID on every
  // launch.  They must not cross the browser/native handoff boundary.  Rewrite
  // the executable document to content-addressed asset IDs so identical source
  // material produces byte-identical sidecars across captures.
  const stableAssets = new Map();
  const ambiguousAssetIds = new Set();
  for (const asset of materialized.assets) {
    const id = `pulp-materialized-asset-${asset.sha256}`;
    materialized.html = materialized.html.split(asset.url).join(id);
    for (const binding of materialized.font_bindings || []) {
      if (binding.url === asset.url) binding.asset_id = id;
    }
    if (!stableAssets.has(id)) {
      stableAssets.set(id, {
        id,
        mime_type: asset.mime_type,
        byte_length: asset.byte_length,
        data_base64: asset.data_base64,
        sha256: asset.sha256,
        ...(asset.vendor_kind ? { vendor_kind: asset.vendor_kind } : {}),
      });
    } else {
      const existing = stableAssets.get(id);
      if (existing.vendor_kind && asset.vendor_kind &&
          existing.vendor_kind !== asset.vendor_kind) {
        // Conflicting provenance for identical bytes is ambiguous. Preserve
        // the asset and require a later explicit capture to classify it.
        delete existing.vendor_kind;
        ambiguousAssetIds.add(id);
      } else if (!ambiguousAssetIds.has(id) && !existing.vendor_kind && asset.vendor_kind) {
        existing.vendor_kind = asset.vendor_kind;
      }
    }
  }
  materialized.assets = [...stableAssets.values()];
  const stableFontBindings = new Map();
  for (const binding of materialized.font_bindings || []) {
    if (!binding.asset_id) {
      throw new Error(`captured font face ${binding.family} did not resolve to an asset`);
    }
    const stable = {
      family: binding.family,
      asset_id: binding.asset_id,
      weight: binding.weight,
      style: binding.style,
      unicode_range: binding.unicode_range,
      // Native font managers do not implement CSS @font-face unicode-range
      // selection. Give every packaged face a stable private family alias so
      // the materialized text join can select the exact subset Chromium used.
      runtime_family: `${binding.family} [${binding.asset_id}]`,
    };
    const key = JSON.stringify(stable);
    if (!stableFontBindings.has(key)) stableFontBindings.set(key, stable);
  }
  materialized.font_bindings = [...stableFontBindings.values()];
  if (materialized.html.includes("blob:")) {
    throw new Error("materialized document retained an unresolved blob URL");
  }
  return materialized;
}

async function captureMaterializedSurfaceStyle(cdp) {
  const result = await cdp.call("Runtime.evaluate", {
    expression: `(() => {
      const color = (node) => {
        if (!node) return '';
        const value = String(getComputedStyle(node).backgroundColor || '').trim();
        return value.length <= 128 ? value : '';
      };
      const opaque = (value) => {
        if (!value || value === 'transparent') return false;
        const match = value.match(/^rgba?\\(([^)]+)\\)$/i);
        if (!match) return true;
        const parts = match[1].split(',').map((part) => Number(part.trim()));
        return parts.length < 4 || (Number.isFinite(parts[3]) && parts[3] > 0);
      };
      const body = color(document.body);
      const html = color(document.documentElement);
      return { background_color: opaque(body) ? body : html };
    })()`,
    returnByValue: true,
  });
  const value = result.result?.value;
  const background = String(value?.background_color ?? '').trim();
  return {
    background_color: background.length <= 128 ? background : '',
  };
}

async function captureMaterializedCoordinateSpace(cdp, captureOrigin) {
  const elementResult = await cdp.call("Runtime.evaluate", {
    expression: `(() => {
      if (!document.body) return null;
      const preferred = document.getElementById('root');
      let element = preferred;
      if (!element) {
        for (const child of document.body.children) {
          const rect = child.getBoundingClientRect();
          if (rect.width > 0 && rect.height > 0) { element = child; break; }
        }
      }
      if (!element) return null;
      return element;
    })()`,
    returnByValue: false,
  });
  const objectId = elementResult.result?.objectId;
  if (!objectId) return null;
  let quad;
  try {
    // CDP's box model is the authoritative transformed quadrilateral. Unlike
    // getBoundingClientRect(), it retains rotation/skew; unlike getBoxQuads(),
    // it is available in the Chromium revision used by the importer.
    const [metricsResult, boxResult] = await Promise.all([
      cdp.call("Runtime.callFunctionOn", {
        objectId,
        functionDeclaration: `function () {
          return { width: Number(this.offsetWidth),
            height: Number(this.offsetHeight) };
        }`,
        returnByValue: true,
      }),
      cdp.call("DOM.getBoxModel", { objectId }),
    ]);
    const metrics = metricsResult.result?.value;
    const border = boxResult.model?.border;
    if (!metrics || !Array.isArray(border) || border.length !== 8) return null;
    quad = {
      width: Number(metrics.width), height: Number(metrics.height),
      p1: { x: Number(border[0]), y: Number(border[1]) },
      p2: { x: Number(border[2]), y: Number(border[3]) },
      p4: { x: Number(border[6]), y: Number(border[7]) },
    };
  } finally {
    await cdp.call("Runtime.releaseObject", { objectId });
  }
  const relative = structuredClone(quad);
  for (const point of [relative.p1, relative.p2, relative.p4]) {
    point.x -= captureOrigin.left;
    point.y -= captureOrigin.top;
  }
  return materializedCoordinateSpaceFromQuad(relative);
}

async function runProbe(options) {
  const browserPath = required(options.values, "--browser");
  const timeoutMs = positiveInteger(
    options.values, "--timeout-ms", 15000);
  const profileDir = await createEmptyProfile(
    options.values.get("--profile-dir"));
  const progress = createCaptureProgress("browser-launch");
  let launched;
  const browserCustody = createBrowserCustody();
  let cdp;
  let browser;
  let cleanupPromise;
  const cleanup = () => {
    cleanupPromise ??= (async () => {
      cdp?.close();
      await browserCustody.release();
      await rm(profileDir, {
        force: true,
        recursive: true,
        maxRetries: 3,
        retryDelay: 50,
      });
    })();
    return cleanupPromise;
  };
  activeCleanup = cleanup;
  const expiry = { phase: progress.phase, summary: "" };
  const cancelDeadline = armCleanupDeadline({
    timeoutMs,
    cleanup,
    onExpiring: () => {
      expiry.phase = progress.phase;
      expiry.summary = progress.describe();
    },
    onExpired: () => exitAfterCleanupDeadline(expiry, "", browser),
  });
  try {
    launched = await launchBrowser(
      browserPath, profileDir, timeoutMs,
      (child) => browserCustody.adopt(child));
    cdp = new Cdp(launched.pipe, timeoutMs, progress);
    await cdp.open();
    await cdp.attachToPage();
    progress.enterPhase("page-configuration");
    const version = await cdp.call("Browser.getVersion");
    browser = reportBrowser(version);
    await configurePage(cdp, 320, 240, 1);
    progress.enterPhase("probe-capture");
    const snapshot = await cdp.call("DOMSnapshot.captureSnapshot", {
      computedStyles: ["display"],
      includePaintOrder: true,
      includeDOMRects: true,
    });
    const screenshot = await cdp.call("Page.captureScreenshot", {
      format: "png",
      fromSurface: true,
      captureBeyondViewport: false,
    });
    if (!snapshot.documents?.length || !screenshot.data) {
      throw new Error("required DOMSnapshot/Page capture result was empty");
    }
    process.stdout.write(`${JSON.stringify({
      ok: true,
      product: version.product,
      protocolVersion: version.protocolVersion,
      revision: version.revision,
    })}\n`);
  } catch (error) {
    error.phase = error.phase || progress.phase;
    throw error;
  } finally {
    cancelDeadline();
    await cleanup();
    if (activeCleanup === cleanup) activeCleanup = null;
  }
}

async function runCapture(options) {
  const browserPath = required(options.values, "--browser");
  const inputPath = required(options.values, "--input");
  const rootPath = required(options.values, "--root");
  const outputDir = path.resolve(required(options.values, "--output"));
  // `--width` pins the viewport a caller already knows the layout resolves at.
  // `--initial-width` only seeds the automatic correction, which is free to
  // grow past it. Accepting both would silently honour one and drop the other.
  const pinnedWidth = positiveInteger(options.values, "--width");
  if (pinnedWidth !== undefined && options.values.has("--initial-width")) {
    throw new Error("--width and --initial-width are mutually exclusive");
  }
  const initialWidth = pinnedWidth ?? positiveInteger(
    options.values, "--initial-width", 1280);
  const initialHeight = positiveInteger(
    options.values, "--initial-height", 800);
  const dpr = positiveInteger(options.values, "--dpr", 2);
  if (dpr !== 2) throw new Error("browser capture currently requires DPR 2");
  validateCaptureDimensions(initialWidth, initialHeight, dpr);
  const timeoutMs = positiveInteger(
    options.values, "--timeout-ms", 90000);
  const interactionPlanPath = options.values.get("--interactions");
  const fitAuthoredFrame = options.flags.has("--fit-authored-frame");
  if (fitAuthoredFrame && pinnedWidth !== undefined) {
    throw new Error("--fit-authored-frame cannot be combined with --width");
  }
  if (fitAuthoredFrame && interactionPlanPath) {
    throw new Error(
      "--fit-authored-frame cannot be combined with --interactions");
  }
  const interactionPlan = interactionPlanPath
    ? await readInteractionPlan(interactionPlanPath)
    : null;
  const allowNetwork = options.flags.has("--allow-network");
  const declaredNetworkOrigins =
    options.multiValues.get("--declared-network-origin") ?? [];
  const allowedExternalOrigins = allowNetwork
    ? expandAuditedProviderDependencies(
        normalizeDeclaredHttpsOrigins(declaredNetworkOrigins))
    : [];
  const resolvedExternalOrigins = allowNetwork
    ? await resolvePublicHttpsOrigins(allowedExternalOrigins)
    : new Map();
  const authorized = await authorizeInput(rootPath, inputPath);
  const sourceBytes = await readFile(authorized.input);
  const profileArg = options.values.get("--profile-dir");
  let profileDir = await createEmptyProfile(profileArg);
  const profileDirs = [profileDir];
  await mkdir(outputDir, { recursive: true });

  const progress = createCaptureProgress("loopback-server");
  let server;
  let denyProxy;
  let launched;
  const browserCustody = createBrowserCustody();
  let cdp;
  let browser;
  let restarted = false;
  let cleanupPromise;
  const cleanup = () => {
    cleanupPromise ??= (async () => {
      cdp?.close();
      await browserCustody.release();
      await denyProxy?.close();
      await server?.close();
      for (const directory of profileDirs) {
        await rm(directory, {
          force: true,
          recursive: true,
          maxRetries: 3,
          retryDelay: 50,
        });
      }
    })();
    return cleanupPromise;
  };
  activeCleanup = cleanup;
  const expiry = { phase: progress.phase, summary: "" };
  const cancelDeadline = armCleanupDeadline({
    timeoutMs,
    cleanup,
    onExpiring: () => {
      expiry.phase = progress.phase;
      expiry.summary = progress.describe() +
        (restarted ? "; the browser had been restarted once" : "");
    },
    onExpired: () => exitAfterCleanupDeadline(expiry, outputDir, browser),
  });
  try {
    server = await serveAuthorizedRoot(
      authorized.root, authorized.relativeEntry);
    if (!allowNetwork || resolvedExternalOrigins.size === 0) {
      denyProxy = await serveDenyProxy();
    }
    // The page is laid out and rastered at `dpr` through
    // Emulation.setDeviceMetricsOverride, but Chrome composites a
    // backdrop-filter against the browser's own device scale. Headless runs
    // at 1, and with the two disagreeing a frosted box came back with
    // unblurred streaks of what was behind it. Launching at the capture scale
    // makes the emulated and real scales agree, and the frame then matches a
    // plain Chrome screenshot at that scale. The flag reads the same `dpr` the
    // emulation does, so it follows the capture scale if DPR 2 stops being the
    // only one accepted above.
    const deviceScaleArgs = [`--force-device-scale-factor=${dpr}`];
    let healthMonitor;
    let responseStatuses;
    let networkGuard;
    let pendingNetwork;
    // Launches a browser and loads the page. Its `crashed` promise settles when
    // this page's renderer crashes.
    const openPage = async () => {
      progress.enterPhase("browser-launch");
      launched = await launchBrowser(
        browserPath, profileDir, timeoutMs,
        (child) => browserCustody.adopt(child),
        denyProxy
          ? [
              ...deviceScaleArgs,
              "--disable-quic",
              "--force-webrtc-ip-handling-policy=disable_non_proxied_udp",
              "--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE 127.0.0.1",
              `--proxy-server=${denyProxy.url}`,
              `--proxy-bypass-list=<-loopback>;${server.origin}`,
            ]
          : [
              ...deviceScaleArgs,
              "--disable-quic",
              "--force-webrtc-ip-handling-policy=disable_non_proxied_udp",
              `--host-resolver-rules=${
                hostResolverRules(resolvedExternalOrigins)}`,
            ]);
      cdp = new Cdp(launched.pipe, timeoutMs, progress);
      await cdp.open();
      await cdp.attachToPage();
      const crashed = new Promise((resolve) => {
        cdp.on("Inspector.targetCrashed", resolve);
      });

      progress.enterPhase("page-configuration");
      browser = reportBrowser(await cdp.call("Browser.getVersion"));
      const expectedBrowser = {
        product: canonicalBrowserProduct(
          options.values.get("--browser-product") ?? ""),
        version: options.values.get("--browser-version") ?? "",
        protocol_version: options.values.get("--browser-protocol-version") ?? "",
        build_hash: options.values.get("--browser-build-hash") ?? "",
      };
      if ((expectedBrowser.product &&
           browser.product !== expectedBrowser.product) ||
          (expectedBrowser.version && browser.version !== expectedBrowser.version) ||
          (expectedBrowser.protocol_version &&
           browser.protocol_version !== expectedBrowser.protocol_version) ||
          (expectedBrowser.build_hash &&
           browser.build_hash !== expectedBrowser.build_hash)) {
        const error = new Error(
          `selected browser identity changed during capture: expected ` +
          `${expectedBrowser.product}/${expectedBrowser.version} ` +
          `protocol=${expectedBrowser.protocol_version} ` +
          `build=${expectedBrowser.build_hash}, got ` +
          `${browser.product}/${browser.version} ` +
          `protocol=${browser.protocol_version} build=${browser.build_hash}`);
        error.code = "browser-identity-drift";
        throw error;
      }
      await configurePage(cdp, initialWidth, initialHeight, dpr);
      await installDynamicWorkTracker(cdp);
      healthMonitor = installCaptureHealthMonitor(cdp);
      responseStatuses = recordResponseStatuses(cdp);
      networkGuard = installNetworkGuard(
        cdp, server.origin, allowedExternalOrigins, server.privatePrefix);
      await networkGuard.enable();
      const requests = new Set();
      pendingNetwork = requests;
      cdp.on("Network.requestWillBeSent", ({ requestId }) => {
        requests.add(requestId);
      });
      cdp.on("Network.loadingFinished", ({ requestId }) => {
        requests.delete(requestId);
      });
      cdp.on("Network.loadingFailed", ({ requestId }) => {
        requests.delete(requestId);
      });

      progress.enterPhase("navigation");
      const loaded = cdp.waitFor("Page.loadEventFired");
      const navigation = await cdp.call("Page.navigate", {
        url: server.entryUrl,
      });
      if (navigation.errorText) {
        throw new Error(`navigation failed: ${navigation.errorText}`);
      }
      await loaded;
      return { crashed };
    };

    // Each page-settle round first settles the Web Animations and videos the
    // page has by then, so a moving one, including one started mid-settle by
    // a font load or a late timer, cannot keep the layout from settling.
    const settleFrozen = (settleOptions) => waitForStable(cdp, {
      ...settleOptions,
      beforeSample: () => freezeMotion(cdp, { declareSources: false }),
    });

    // A page that is lost before it answered once has given the capture
    // nothing yet, so one fresh browser may start over, under the same
    // deadline. A second loss fails the capture.
    let { crashed } = await openPage();
    progress.enterPhase("page-settle");
    let loss = await pageLoss(
      () => disableMotion(cdp), crashed, pageAnswerLimitMs(timeoutMs));
    if (loss) {
      writeSync(process.stderr.fd,
        `[browser-capture] the loaded page is lost: ${loss}; ` +
        "restarting the browser once\n");
      restarted = true;
      progress.enterPhase("browser-restart");
      await browserCustody.discard();
      profileDir = await createEmptyProfile(
        profileArg ? `${profileArg}-restart` : undefined);
      profileDirs.push(profileDir);
      ({ crashed } = await openPage());
      progress.enterPhase("page-settle");
      loss = await pageLoss(() => disableMotion(cdp), crashed);
    }
    if (loss) {
      const error = new Error(
        `the loaded page is lost: ${loss}; the browser had been restarted once`);
      error.code = "browser-page-lost";
      throw error;
    }
    const firstSettle = await settleFrozen({
      networkIdle: () => pendingNetwork.size === 0,
      // Runnable design frameworks can briefly plateau before their
      // dynamically-loaded render helpers commit. Observe a full readiness
      // window before running completion hooks or freezing the page.
      minimumElapsedMs: 1000,
    });
    let readiness = await awaitExplicitReadiness(cdp);
    let rendererHooks = await finalizeKnownRenderers(cdp);
    const rendererSettle = await settleFrozen({
      networkIdle: () => pendingNetwork.size === 0,
    });
    let resolvedViewportWidth = initialWidth;
    let resolvedViewportHeight = initialHeight;
    let fitSettle = { rounds: 0, stableRounds: 0, elapsedMs: 0 };
    let viewportResolution = null;
    if (fitAuthoredFrame) {
      progress.enterPhase("authored-viewport-discovery");
      const discoveredFrame = await measureAuthoredFrame(cdp);
      if (!discoveredFrame) {
        throw authoredFrameUnavailable(
          "the first occupying body child did not resolve to a finite frame");
      }
      const target = {
        width: Math.ceil(discoveredFrame.authoredWidth),
        height: Math.ceil(discoveredFrame.authoredHeight),
      };
      validateCaptureDimensions(
        target.width, target.height, dpr, "derived authored viewport");
      resolvedViewportWidth = target.width;
      resolvedViewportHeight = target.height;
      await cdp.call("Emulation.setDeviceMetricsOverride", {
        width: target.width,
        height: target.height,
        deviceScaleFactor: dpr,
        mobile: false,
        screenWidth: target.width,
        screenHeight: target.height,
      });
      progress.enterPhase("authored-viewport-reload");
      const reloaded = cdp.waitFor("Page.loadEventFired");
      await cdp.call("Page.reload", { ignoreCache: false });
      await reloaded;
      progress.enterPhase("page-settle");
      await disableMotion(cdp);
      const reloadSettle = await settleFrozen({
        networkIdle: () => pendingNetwork.size === 0,
        minimumElapsedMs: 1000,
      });
      readiness = await awaitExplicitReadiness(cdp);
      rendererHooks = await finalizeKnownRenderers(cdp);
      const reloadRendererSettle = await settleFrozen({
        networkIdle: () => pendingNetwork.size === 0,
      });
      fitSettle = {
        rounds: reloadSettle.rounds + reloadRendererSettle.rounds,
        stableRounds:
          reloadSettle.stableRounds + reloadRendererSettle.stableRounds,
        elapsedMs: reloadSettle.elapsedMs + reloadRendererSettle.elapsedMs,
      };
      const verifiedFrame = await measureAuthoredFrame(cdp);
      if (!verifiedFrame) {
        throw authoredFrameUnavailable(
          "the authored frame disappeared after the same-target reload");
      }
      verifyAuthoredViewport(verifiedFrame, target);
      viewportResolution = {
        mode: "authored-frame-fixed-point",
        source: "first-occupying-body-child",
        discovered_frame: discoveredFrame,
        target,
        verified_frame: verifiedFrame,
        fixed_point: true,
        contained: true,
        reload_count: 1,
      };
    }
    let interactionReport = null;
    let interactionReadiness = null;
    let interactionNavigationGuard = null;
    let interactionSettle = { rounds: 0, stableRounds: 0, elapsedMs: 0 };
    if (interactionPlan) {
      progress.enterPhase("browser-interactions");
      interactionNavigationGuard =
        await createMainFrameNavigationGuard(cdp);
      const settleAfterInteraction = async () => {
        const settled = await settleFrozen({
          networkIdle: () => pendingNetwork.size === 0,
          minimumElapsedMs: 100,
        });
        interactionSettle.rounds += settled.rounds;
        interactionSettle.stableRounds += settled.stableRounds;
        interactionSettle.elapsedMs += settled.elapsedMs;
      };
      interactionReport = await executeInteractionPlan(
        cdp, interactionPlan, {
          navigationGuard: interactionNavigationGuard,
          settle: settleAfterInteraction,
        });
      interactionReadiness = await awaitExplicitReadiness(
        cdp, "__pulpInteractionReady");
      rendererHooks = mergeRendererHooks(
        rendererHooks, await finalizeKnownRenderers(cdp));
      await settleAfterInteraction();
      await interactionNavigationGuard.assertUnchanged();
      progress.enterPhase("page-settle");
    }
    // Keep the viewport that authored the responsive layout. Resizing it to the
    // measured document extent creates a feedback loop for 100vh/min-height
    // application shells: the act of measuring changes the page being measured.
    // CDP can capture content beyond the viewport directly, so one settled
    // layout is both more deterministic and more faithful.
    let finalExtent = await measureDocumentExtent(cdp);
    let widthSettle = { rounds: 0, stableRounds: 0, elapsedMs: 0 };
    if (!fitAuthoredFrame && finalExtent.left < 0) {
      if (pinnedWidth !== undefined) {
        // A pinned width is the caller's answer, and the layout was authored
        // at it before this measurement. Growing past it would replace that
        // answer with a guess, so report what the pin left uncorrected.
        throw negativeLeftOverflowError(finalExtent.left, pinnedWidth);
      }
      // Fixed-width canvases are commonly centered in a viewport smaller than
      // their authored surface. Their negative left edge cannot be recovered
      // by captureBeyondViewport. Grow width once by both clipped margins,
      // then settle the responsive layout again. Each axis gets at most one
      // bounded correction so responsive shells cannot enter a growth loop.
      resolvedViewportWidth =
        initialWidth + Math.ceil(-2 * finalExtent.left);
      if (resolvedViewportWidth > MAX_LOGICAL_CAPTURE_DIMENSION) {
        const error = new Error(
          `centered content requires a ${resolvedViewportWidth}px viewport`);
        error.code = "capture-viewport-too-wide";
        throw error;
      }
      validateCaptureDimensions(
        resolvedViewportWidth, resolvedViewportHeight, dpr);
      await cdp.call("Emulation.setDeviceMetricsOverride", {
        width: resolvedViewportWidth,
        height: resolvedViewportHeight,
        deviceScaleFactor: dpr,
        mobile: false,
        screenWidth: resolvedViewportWidth,
        screenHeight: resolvedViewportHeight,
      });
      widthSettle = await settleFrozen({
        networkIdle: () => pendingNetwork.size === 0,
      });
      finalExtent = await measureDocumentExtent(cdp);
      if (finalExtent.left < 0) {
        throw negativeLeftOverflowError(finalExtent.left, undefined);
      }
    }
    let heightSettle = { rounds: 0, stableRounds: 0, elapsedMs: 0 };
    if (!fitAuthoredFrame && finalExtent.top < 0) {
      resolvedViewportHeight =
        initialHeight + Math.ceil(-2 * finalExtent.top);
      if (resolvedViewportHeight > MAX_LOGICAL_CAPTURE_DIMENSION) {
        const error = new Error(
          `centered content requires a ${resolvedViewportHeight}px viewport height`);
        error.code = "capture-viewport-too-tall";
        throw error;
      }
      validateCaptureDimensions(
        resolvedViewportWidth, resolvedViewportHeight, dpr);
      await cdp.call("Emulation.setDeviceMetricsOverride", {
        width: resolvedViewportWidth,
        height: resolvedViewportHeight,
        deviceScaleFactor: dpr,
        mobile: false,
        screenWidth: resolvedViewportWidth,
        screenHeight: resolvedViewportHeight,
      });
      heightSettle = await settleFrozen({
        networkIdle: () => pendingNetwork.size === 0,
      });
      finalExtent = await measureDocumentExtent(cdp);
      if (finalExtent.top < 0) {
        // The correction above re-centres CENTRED content by growing the
        // viewport, which is why it is expressed as -2 * top. Content placed
        // ABSOLUTELY above the origin does not move when the viewport grows, so
        // it survives that correction unchanged — and `--height` is the same
        // lever, so refusing with "pass an explicit --height" sent the caller
        // round a loop that could not terminate.
        //
        // Agents write `top: -5px` constantly (a badge nudged over an edge, a
        // ring inset), and refusing the whole design over a few pixels loses
        // the entire panel. Translate instead: push the document down by the
        // overhang so nothing sits above y=0. Relative geometry is untouched —
        // every box moves by the same amount, so the DOM snapshot and the
        // bitmap stay in the same coordinate space as each other.
        const shift = Math.ceil(-finalExtent.top);
        await cdp.call("Runtime.evaluate", {
          expression:
            `(() => { const s = document.createElement('style');` +
            ` s.setAttribute('data-pulp-origin-shift', '${shift}');` +
            ` s.textContent = 'body{margin-top:${shift}px !important}';` +
            ` document.head.appendChild(s); return true; })()`,
          returnByValue: true,
        });
        heightSettle = await settleFrozen({
          networkIdle: () => pendingNetwork.size === 0,
        });
        finalExtent = await measureDocumentExtent(cdp);
        if (finalExtent.top < 0) {
          const error = new Error(
            `content still begins at y=${finalExtent.top}px after a ` +
            `${shift}px origin shift. Something re-anchors to the viewport ` +
            "(position: fixed, or a negative margin on <html>), which a " +
            "document-level shift cannot move.");
          error.code = "capture-negative-overflow";
          throw error;
        }
      }
    }
    if (finalExtent.left < 0 || finalExtent.top < 0) {
      const error = new Error(
        `content begins outside the corrected viewport at ` +
        `(${finalExtent.left}, ${finalExtent.top})`);
      error.code = "capture-negative-overflow";
      throw error;
    }
    // Settle oversized authored surfaces before Chromium captures beyond the
    // viewport. This lets valid resize-aware canvases repaint while preserving
    // the planted resize-clear negative control.
    let captureExtentCanvasSignatures = [];
    const extentExceedsViewport =
      finalExtent.width > resolvedViewportWidth ||
      finalExtent.height > resolvedViewportHeight;
    if (extentExceedsViewport) {
      const overflowSnapshot = snapshotToCssPixels(
        await cdp.call("DOMSnapshot.captureSnapshot", {
          computedStyles: ["display"],
          includePaintOrder: true,
          includeDOMRects: true,
        }), dpr);
      captureExtentCanvasSignatures =
        await captureCanvasRasterSignatures(cdp, overflowSnapshot);
      validateCaptureDimensions(
        finalExtent.width, finalExtent.height, dpr,
        "settled capture viewport");
      let settledWidth = Math.max(resolvedViewportWidth, finalExtent.width);
      let settledHeight = Math.max(resolvedViewportHeight, finalExtent.height);
      // A responsive shell can reveal a second, slightly larger extent after
      // the first viewport resize (for example a min-height that resolves
      // against the new viewport).  Follow that fixed point a bounded number
      // of times instead of publishing an incomplete capture or allowing an
      // unbounded resize loop.  The maximum logical/device-pixel checks still
      // apply on every iteration.
      const MAX_EXTENT_SETTLE_RESIZES = 3;
      let extentResizeCount = 0;
      while (true) {
        await setCaptureViewport(cdp, settledWidth, settledHeight, dpr);
        resolvedViewportWidth = settledWidth;
        resolvedViewportHeight = settledHeight;
        await settleFrozen({
          networkIdle: () => pendingNetwork.size === 0,
        });
        finalExtent = await measureDocumentExtent(cdp);
        if (finalExtent.width <= resolvedViewportWidth &&
            finalExtent.height <= resolvedViewportHeight) break;
        if (++extentResizeCount >= MAX_EXTENT_SETTLE_RESIZES) {
          const error = new Error(
            `document extent ${finalExtent.width}x${finalExtent.height} ` +
            `grew beyond settled viewport ${resolvedViewportWidth}x` +
            `${resolvedViewportHeight} after ${extentResizeCount} resizes`);
          error.code = "capture-extent-not-contained";
          throw error;
        }
        settledWidth = Math.max(resolvedViewportWidth, finalExtent.width);
        settledHeight = Math.max(resolvedViewportHeight, finalExtent.height);
        validateCaptureDimensions(
          settledWidth, settledHeight, dpr, "settled capture viewport");
      }
      await verifyCanvasRasterSignatures(
        cdp, captureExtentCanvasSignatures,
        { allowDeterministicRepaint: true });
    }
    await cdp.call("Runtime.evaluate", {
      expression: "scrollTo(0, 0); true",
      returnByValue: true,
    });

    progress.enterPhase("same-frame-capture");
    await interactionNavigationGuard?.assertUnchanged();
    // After load, fonts, readiness and every settle, and before anything of
    // the frame is read: Web Animations, videos and the clock they run on are
    // the motion the stylesheet and scheduler stubs above cannot stop. The
    // page-settle passes above already settled what existed at load.
    const motion = await freezeMotion(cdp);
    const presentationEncoding = horizonPresentationEncoding(motion);
    motion.horizon_presentation_format = presentationEncoding?.format ?? null;
    const stableScreenshot = (options) => captureStableScreenshot(cdp, options,
      undefined, undefined, undefined, presentationEncoding);
    // The executable document is read only for the imports that publish it
    // (--emit materialized-runtime and --materialized-canvas-composition; see
    // browser_import_captures_materialized_document). Blob URL fonts do not
    // need it: font-faces.json reads those faces in the page. Skipping the
    // read leaves the page untouched: the install script still runs, and the read
    // only copies the globals it filled. It does change two things: virtual
    // time pauses sooner after the settle, because nothing runs between here
    // and the freeze below, and the read's own blob-asset failures (too many
    // blobs, a blob it could not capture, more than 64 MiB) cannot fire.
    const materializedDocument = options.flags.has("--omit-materialized-document")
      ? null
      : await progress.time(
        "materialized-document", () => captureMaterializedDocument(cdp));
    // The url() faces a plain page loads from files beside it, read while
    // virtual time still runs, since each read is a fetch.
    const pageFontFaces = await capturePageFontFaces(cdp, {
      privatePrefix: server.privatePrefix,
      allowNetwork,
      statuses: responseStatuses,
    });
    // Pause page virtual time before collecting any sidecar. Canvas/WebGL
    // requestAnimationFrame callbacks and timers must not advance while DOM,
    // semantics, tokens, health, and the authoritative pixels are read.
    // Remeasure after the final permitted presentation boundary. A scroll
    // listener or already-queued callback may have changed the document since
    // the settle-time measurement; every consumer below must describe the
    // frozen frame.
    finalExtent = await freezeAndMeasureDocumentExtent(cdp);
    if (materializedDocument) {
      // The executable React subtree may deliberately leave its root
      // transparent and rely on the document/body surface for the accepted
      // frame.  A native materialization has no browser body behind it, so
      // retain that frozen surface colour as part of the capture contract.
      materializedDocument.surface_style =
        await captureMaterializedSurfaceStyle(cdp);
      materializedDocument.coordinate_space =
        await captureMaterializedCoordinateSpace(cdp, finalExtent);
      const frameTime = await cdp.call("Runtime.evaluate", {
        expression:
          "Number(globalThis.__pulpLastAnimationFrameTimestamp || 0)",
        returnByValue: true,
      });
      const value = Number(frameTime.result?.value ?? 0);
      if (Number.isFinite(value) && value >= 0)
        materializedDocument.presentation_time_ms = value;
    }
    if (finalExtent.left < 0 || finalExtent.top < 0) {
      const error = new Error(
        `frozen content begins outside the corrected viewport at ` +
        `(${finalExtent.left}, ${finalExtent.top})`);
      error.code = "capture-negative-overflow";
      throw error;
    }
    // Symmetric with the rule above. Content past the top or left is refused;
    // content past a clipping edge was silently dropped, so a panel could ship
    // with parameters bound to controls nobody can see.
    const clippedControls = await measureClippedControls(cdp);
    if (clippedControls.length > 0) {
      const detail = clippedControls
        .map(c => `${c.binding || "(unbound)"} cut by ${c.lost}px inside .${c.by}`)
        .join("; ");
      const error = new Error(
        `${clippedControls.length} bound control(s) are clipped out of view: ` +
        `${detail}. The panel declares a frame smaller than its own content; ` +
        "give the root the height its content needs, or remove what does not fit.");
      error.code = "capture-control-clipped";
      throw error;
    }
    const captureWidth = finalExtent.width;
    const captureHeight = finalExtent.height;

    // Where the authored frame sits INSIDE the captured image. Measured HERE,
    // while the page is still live — the envelope is assembled after teardown,
    // and evaluating there returns null.
    //
    // The capture is deliberately larger than the design: the root carries its
    // own padding, and the width growth above extends past a centered canvas so
    // captureBeyondViewport does not clip it. Both are correct; shrinking the
    // image would clip the drop shadows the growth exists to preserve. What was
    // missing is the OFFSET. Without it a consumer must guess where the design
    // starts, and a centered guess is wrong because the growth is asymmetric —
    // it scored a visually-close panel as 73% different, and two phantom
    // "renderer bugs" (a 9x-too-tall caret, advances 1/8 px short) were both
    // this offset misread as pixel error.
    //
    // Legacy capture keeps this offset best-effort: a missing frame degrades to
    // "cannot align" rather than failing otherwise usable evidence. Fit mode
    // promised a verified frame, so it must still exist at this final boundary.
    let authoredFrame = null;
    try {
      const box = await measureAuthoredFrame(cdp);
      if (!box && fitAuthoredFrame) {
        throw authoredFrameUnavailable(
          "the authored frame disappeared before the final capture boundary");
      }
      if (box) {
        if (fitAuthoredFrame) {
          verifyAuthoredViewport(box, {
            width: viewportResolution.target.width,
            height: viewportResolution.target.height,
          });
          viewportResolution.verified_frame = box;
        }
        // Relative to the capture origin — the document extent's top-left,
        // which is negative for content starting left of the viewport.
        authoredFrame = {
          x: box.x - finalExtent.left,
          y: box.y - finalExtent.top,
          width: box.width,
          height: box.height,
        };
      }
    } catch (error) {
      if (fitAuthoredFrame) throw error;
      authoredFrame = null;
    }
    validateCaptureDimensions(
      captureWidth, captureHeight, dpr, "final capture extent");
    const screenshotOptions = {
      format: "png",
      // Chrome may dispatch a viewport resize while producing a
      // captureBeyondViewport screenshot. Canvas-backed panels commonly use
      // that event to reset their backing store; with page animation frozen
      // there is no subsequent rAF to repaint it, so the accepted frame would
      // silently lose the canvas. The settled extent equals the authored
      // viewport for the common full-panel case (including Spectr), where a
      // viewport screenshot is both complete and preserves the painted
      // backing stores. Only request beyond-viewport capture when content
      // actually exceeds the active viewport.
      captureBeyondViewport:
        captureWidth > resolvedViewportWidth ||
        captureHeight > resolvedViewportHeight,
      fromSurface: true,
      clip: {
        x: 0,
        y: 0,
        width: captureWidth,
        height: captureHeight,
        scale: 1,
      },
    };
    const snapshot = snapshotToCssPixels(
      await cdp.call("DOMSnapshot.captureSnapshot", {
        computedStyles: COMPUTED_STYLES,
        includePaintOrder: true,
        includeDOMRects: true,
        includeBlendedBackgroundColors: true,
        includeTextColorOpacities: true,
      }), dpr);
    // Before anything reads it: every sidecar below and the persisted bytes
    // (and so their hash binding) see masked strings, never the secret.
    maskSecretText(snapshot, COMPUTED_STYLES);
    // Canvas paint is captured after the final presented browser frame below;
    // the DOMSnapshot already provides its stable backend-node identities.
    let canvasAssets = [];
    const semanticReport = await progress.time("semantics", () =>
      evaluateSemantics(cdp, snapshot, {
        width: captureWidth,
        height: captureHeight,
        device_scale_factor: dpr,
      }));
    if (materializedDocument) {
      // Semantics and painted geometry were resolved from the same frozen
      // DOMSnapshot. Keep a bounded, renderer-neutral binding manifest beside
      // the executable document so the live native behavior tree can be joined
      // to DesignIR by Chromium identity rather than by text/bounds heuristics.
      materializedDocument.semantic_bindings = semanticReport.candidates
        .filter((candidate) =>
          candidate.resolved === true &&
          Number.isSafeInteger(candidate.backend_node_id) &&
          candidate.backend_node_id > 0)
        .map((candidate, index) => ({
          index,
          backend_node_id: candidate.backend_node_id,
          anchor: `chromium:backend-node:${candidate.backend_node_id}`,
          kind: String(candidate.kind ?? "unknown"),
          tag: String(candidate.tag ?? ""),
          name: String(candidate.name ?? ""),
          ...(candidate.pulp_id ? { pulp_id: String(candidate.pulp_id) } : {}),
          bounds: {
            left: Number(candidate.bounds?.left ?? 0),
            top: Number(candidate.bounds?.top ?? 0),
            width: Number(candidate.bounds?.width ?? 0),
            height: Number(candidate.bounds?.height ?? 0),
          },
        }));
    }
    const tokenReport = await progress.time(
      "design-tokens", () => evaluateDesignTokens(cdp));
    // Read before time resumes, like every other DOM-derived sidecar: the
    // faces reported have to be the ones the frozen frame was shaped with.
    const platformFontReport = await progress.time("platform-fonts", () =>
      evaluatePlatformFonts(cdp, snapshot, COMPUTED_STYLES));
    // Whether the native theme painted each form control is decided by who
    // styled it, which only matched-rule origins can say. Written INTO the
    // snapshot below, so the verdict is bound by the same hash as the boxes.
    const formControlTheme = await progress.time("form-control-theme", () =>
      evaluateFormControlTheme(cdp, snapshot, COMPUTED_STYLES));
    if (materializedDocument) {
      materializedDocument.layout_bindings = buildMaterializedLayoutBindings(
        snapshot, materializedDocument.coordinate_space);
      materializedDocument.text_bindings = buildMaterializedTextBindings(
        snapshot, platformFontReport, materializedDocument.coordinate_space);
      // CDP returns the positional style rows, but not the names we supplied
      // in the capture request.  The serialized DOM snapshot gains that
      // self-describing field below; give the same complete view to the paint
      // binder now so same-frame SVG paint cannot silently collapse to an
      // empty stream.
      materializedDocument.paint_bindings = buildMaterializedPaintBindings(
        { ...snapshot, computedStyleNames: COMPUTED_STYLES },
        materializedDocument.coordinate_space);
      const pseudoEvidence = buildMaterializedPseudoBindings(
        { ...snapshot, computedStyleNames: COMPUTED_STYLES },
        materializedDocument.coordinate_space);
      materializedDocument.pseudo_bindings = pseudoEvidence.bindings;
      materializedDocument.pseudo_diagnostics = pseudoEvidence.diagnostics;
    }
    const captureHealth = await progress.time("capture-health", () =>
      verifyCaptureHealth(cdp, snapshot, healthMonitor, networkGuard.blocked));
    await networkGuard.awaitProvenance();
    // Every sidecar above is read from the DOM while virtual time is paused.
    // Pixels are different: the compositor cannot present a new frame with
    // virtual time paused, so the screenshot loop below runs with virtual time
    // released again.
    // An overflow screenshot can resize the capture surface. Snapshot every
    // canvas before that boundary and verify it immediately after the accepted
    // stable frame; a resize handler that clears or changes a backing store is
    // rejected before any incomplete browser evidence is published.
    const overflowCanvasSignatures = screenshotOptions.captureBeyondViewport
      ? await captureCanvasRasterSignatures(cdp, snapshot)
      : [];
    await resumeDynamicTime(cdp);
    // Compositor-backed pages can need several post-freeze presentation
    // boundaries even after DOM/timer motion is frozen. Always observe the
    // complete bounded horizon, then require a byte-identical trailing run;
    // an early A,A plateau must not hide a later B,B presentation.
    let screenshotBytes = await progress.time("stable-screenshot", () =>
      stableScreenshot(screenshotOptions));
    // A compositor can miss the required identical tail at the very end of a
    // bounded horizon even though its next horizon is completely still. Give
    // that observable proof one fresh bounded attempt; keeping the common path
    // at 32 frames avoids spending the whole capture deadline on pages that
    // were already stable.
    if (!screenshotBytes)
      screenshotBytes = await progress.time("stable-screenshot", () =>
        stableScreenshot(screenshotOptions));
    if (!screenshotBytes) {
      const error = new Error(
        "the visual frame did not stabilize while capture evidence was collected");
      error.code = "capture-frame-not-deterministic";
      throw error;
    }
    if (overflowCanvasSignatures.length > 0)
      await verifyCanvasRasterSignatures(cdp, overflowCanvasSignatures);
    // This is the authoritative pixel boundary: dynamic time has resumed and
    // the compositor has produced the byte-stable frame stored as browser.png.
    // Semantics, token, font, and health collection all follow the earlier
    // authored-frame check and can execute application-owned DOM hooks. Fit
    // mode must therefore revalidate against the page that produced these
    // accepted pixels, not merely against the pre-sidecar DOM.
    if (fitAuthoredFrame) {
      const acceptedFrame = await measureAuthoredFrame(cdp);
      if (!acceptedFrame) {
        throw authoredFrameUnavailable(
          "the authored frame disappeared before the accepted browser pixels");
      }
      verifyAuthoredViewport(acceptedFrame, {
        width: viewportResolution.target.width,
        height: viewportResolution.target.height,
      });
      viewportResolution.verified_frame = acceptedFrame;
      authoredFrame = {
        x: acceptedFrame.x - finalExtent.left,
        y: acceptedFrame.y - finalExtent.top,
        width: acceptedFrame.width,
        height: acceptedFrame.height,
      };
    }
    // The initial canvas read belongs to the paused DOMSnapshot frame. Some
    // products intentionally need the resumed compositor boundaries above to
    // finish their deterministic analyzer/minimap paint. Pair the composition
    // assets with the accepted stable browser pixels, not with the earlier
    // pre-presentation backing stores; otherwise the chrome plate and canvas
    // layers are individually valid but can never reconstruct browser.png.
    canvasAssets = await progress.time("canvas-assets", () =>
      captureCanvasAssets(
        cdp, snapshot, screenshotOptions, presentationEncoding));
    if (materializedDocument) {
      materializedDocument.canvas_bindings = canvasAssets.map(
        (asset, index) => ({
          index,
          anchor: `chromium:backend-node:${asset.backend_node_id}`,
          ...(asset.pulp_id ? { pulp_id: asset.pulp_id } : {}),
          bounds: {
            left: asset.bounds.left - finalExtent.left,
            top: asset.bounds.top - finalExtent.top,
            width: asset.bounds.width,
            height: asset.bounds.height,
          },
        }));
      // Emit both the replay-friendly arrays and the v2 id-addressed view.
      // Capture is the identity authority: once a source-owned data-pulp-id is
      // present it survives sibling insertion; otherwise the deterministic
      // fallback is retained for v1-shaped inputs and reported by the sidecar.
      Object.assign(materializedDocument,
        normalizeMaterializedBindingDocument(materializedDocument,
          { upgradeSchema: true }));
    }
    // Capture the exact authored body beneath declared moving indicators.
    // Visibility removes only the marked paint without changing its layout,
    // yielding a faithful source for movable control sprites.
    const hiddenIndicators = await cdp.call("Runtime.evaluate", {
      expression: `(() => {
        window.__pulpCaptureIndicatorStyles =
          Array.from(document.querySelectorAll('[data-pulp-indicator]')).map(el => ({
            el,
            value: el.style.getPropertyValue('visibility'),
            priority: el.style.getPropertyPriority('visibility')
          }));
        for (const entry of window.__pulpCaptureIndicatorStyles)
          entry.el.style.setProperty('visibility', 'hidden', 'important');
        return window.__pulpCaptureIndicatorStyles.length;
      })()`,
      returnByValue: true,
    });
    const hiddenIndicatorCount = hiddenIndicators.result?.value ?? 0;
    let staticScreenshotBytes = screenshotBytes;
    if (hiddenIndicatorCount > 0) {
      staticScreenshotBytes = await progress.time("stable-screenshot", () =>
        stableScreenshot(screenshotOptions));
      await cdp.call("Runtime.evaluate", {
        expression: `(() => {
          for (const entry of (window.__pulpCaptureIndicatorStyles || [])) {
            if (entry.value)
              entry.el.style.setProperty('visibility', entry.value, entry.priority);
            else
              entry.el.style.removeProperty('visibility');
          }
          delete window.__pulpCaptureIndicatorStyles;
          return true;
        })()`,
        returnByValue: true,
      });
    }
    if (!staticScreenshotBytes) {
      const error = new Error(
        "the indicator-free visual frame did not stabilize");
      error.code = "capture-static-frame-not-deterministic";
      throw error;
    }
    // Capture the exact static chrome with imperative canvases removed. This
    // is the native-composition plate: typography, SVGs, spacing, modal chrome,
    // and every non-canvas pixel remain Chromium-authoritative, while live
    // CanvasWidget programs can occupy the holes without double-painting the
    // frozen analyzer/minimap frame underneath them. A panel without canvases
    // hides nothing, so its plate is the accepted frame itself.
    const hiddenCanvases = await cdp.call("Runtime.evaluate", {
      expression: `(() => {
        globalThis.__pulpCanvasVisibilityRestore = [];
        for (const canvas of document.querySelectorAll('canvas')) {
          globalThis.__pulpCanvasVisibilityRestore.push({
            canvas,
            value: canvas.style.getPropertyValue('visibility'),
            priority: canvas.style.getPropertyPriority('visibility')
          });
          canvas.style.setProperty('visibility', 'hidden', 'important');
        }
        return globalThis.__pulpCanvasVisibilityRestore.length;
      })()`,
      returnByValue: true,
    });
    const chromeBytes = await progress.time("chrome-frame", () =>
      captureStableFrameWithHiddenPaint(
        cdp, screenshotOptions, screenshotBytes,
        hiddenCanvases.result?.value, presentationEncoding));
    await cdp.call("Runtime.evaluate", {
      expression: `(() => {
        for (const item of globalThis.__pulpCanvasVisibilityRestore || []) {
          if (item.value) item.canvas.style.setProperty(
            'visibility', item.value, item.priority || '');
          else item.canvas.style.removeProperty('visibility');
        }
        delete globalThis.__pulpCanvasVisibilityRestore;
        return true;
      })()`,
      returnByValue: true,
    });
    if (!chromeBytes) {
      const error = new Error(
        "the canvas-free chrome frame did not stabilize");
      error.code = "capture-chrome-not-deterministic";
      throw error;
    }
    // Canvas elements are not necessarily the topmost paint layer. Spectr's
    // minimap canvas, for example, sits below DOM-authored labels. Replaying
    // isolated canvas PNGs over a canvas-free screenshot therefore darkens
    // those labels and cannot reproduce Chromium's stacking order. Record the
    // sparse, browser-composited contribution of all canvases: unchanged
    // pixels stay transparent and changed pixels carry the accepted opaque
    // result. This is validation evidence only; executable per-canvas assets
    // and command-stream bindings remain the shipping/runtime contract.
    const canvasComposition = await progress.time("canvas-composition", () =>
      deriveCanvasCompositionEvidence(cdp, screenshotBytes, chromeBytes));
    // The UA canvas colour, read with a transient probe now that every frame
    // has been captured. Written INTO the snapshot below, beside the
    // transparent root and body backgrounds it completes.
    const documentCanvas = await evaluateDocumentCanvas(cdp);
    await interactionNavigationGuard?.assertUnchanged();
    const pixels = pngDimensions(screenshotBytes);
    if (pixels.width !== captureWidth * dpr ||
        pixels.height !== captureHeight * dpr) {
      const error = new Error(
        `browser screenshot size ${pixels.width}x${pixels.height} does not ` +
        `match ${captureWidth}x${captureHeight} at DPR ${dpr}`);
      error.code = "capture-dpr-mismatch";
      throw error;
    }
    progress.enterPhase("artifact-write");
    const sanitizedSnapshot = sanitizeSnapshot(
      snapshot, server.privatePrefix);
    // Preserve the positional style-name mapping in the exact bytes we bind.
    const snapshotBytes = await progress.time("serialize:dom-snapshot", () =>
      Buffer.from(serializeJson({
        ...sanitizedSnapshot,
        // Bounds have been normalized to CSS pixels. Record Chrome's launch
        // scale separately so a reader knows which grid painted those bounds.
        // An older, emulation-only capture could have this same PNG size.
        paintDeviceScale: dpr,
        computedStyleNames: COMPUTED_STYLES,
        formControlTheme,
        documentCanvas,
      }), "utf8"));
    // Bind measured font metrics to the exact snapshot whose layout they
    // describe. Consumers can reject a stale sidecar before using its scale.
    const snapshotSha256 = sha256(snapshotBytes);
    platformFontReport.snapshot_sha256 = snapshotSha256;
    const interactionReportBytes = interactionReport
      ? serializeJson(interactionReport)
      : "";
    const interactionReportSha256 = interactionReport
      ? sha256(Buffer.from(interactionReportBytes, "utf8"))
      : "";
    await Promise.all([
      writeFile(path.join(outputDir, "browser.png"), screenshotBytes),
      writeFile(
        path.join(outputDir, "browser-static.png"), staticScreenshotBytes),
      writeFile(path.join(outputDir, "browser-chrome.png"), chromeBytes),
      writeFile(path.join(outputDir, "browser-canvas-composite.png"),
        canvasComposition.bytes),
      ...canvasAssets.map((asset) =>
        writeFile(path.join(outputDir, asset.path), asset.bytes)),
      // `layout.styles` rows are positional: entry N is the Nth property of
      // the request. Recording the request order alongside the data keeps the
      // snapshot self-describing, so a consumer never has to hardcode a
      // parallel copy of COMPUTED_STYLES that would silently map a background
      // into a border the first time this list changes.
      writeFile(path.join(outputDir, "dom-snapshot.json"), snapshotBytes),
      writeJson(path.join(outputDir, "semantic-report.json"), semanticReport),
      writeJson(path.join(outputDir, "tokens.json"), tokenReport),
      writeJson(
        path.join(outputDir, "platform-fonts.json"), platformFontReport),
      ...(pageFontFaces.faces.length > 0 || pageFontFaces.dropped.length > 0
        ? [writeJson(path.join(outputDir, "font-faces.json"), pageFontFaces)]
        : []),
      ...(materializedDocument
        ? [progress.time("write:materialized-document", () => writeJson(
            path.join(outputDir, "materialized-document.json"),
            materializedDocument))]
        : []),
      ...(interactionReport
        ? [writeFile(
            path.join(outputDir, "interaction-report.json"),
            interactionReportBytes)]
        : []),
    ]);

    const materializedDocumentSha256 = materializedDocument
      ? await progress.time("hash:materialized-document", () => sha256(
          Buffer.from(serializeJson(materializedDocument), "utf8")))
      : "";

    const browserProductArg = canonicalBrowserProduct(
      options.values.get("--browser-product") ?? "");
    const browserVersionArg = options.values.get("--browser-version") ?? "";
    const envelope = {
      schema: "pulp-browser-capture-v1",
      version: 1,
      provenance: {
        capture_method: "chromium-cdp",
        browser: {
          product: browserProductArg || browser.product,
          version: browserVersionArg || browser.version,
          protocol_version: browser.protocol_version,
          build_hash: browser.build_hash,
          origin: options.values.get("--browser-origin") ?? "system",
        },
        source: {
          entry: authorized.relativeEntry.split(path.sep).join("/"),
          sha256: sha256(sourceBytes),
          ...(materializedDocument
            ? {
                materialized_document: "materialized-document.json",
                materialized_document_sha256: materializedDocumentSha256,
                materialized_asset_count: materializedDocument.assets.length,
              }
            : {}),
        },
        viewport: {
          initial: { width: initialWidth, height: initialHeight },
          // Equal initial and resolved widths mean either that no correction
          // was needed or that none was allowed. A replay has to tell those
          // apart, so record which of the two produced this width.
          width_pinned: pinnedWidth !== undefined,
          resolved: {
            width: resolvedViewportWidth,
            height: resolvedViewportHeight,
          },
          ...(viewportResolution
            ? { resolution: viewportResolution }
            : {}),
          document: {
            width: captureWidth,
            height: captureHeight,
            primary_surface: finalExtent.primarySurface,
          },
          device_scale_factor: dpr,
        },
        locale: "en-US",
        timezone: "UTC",
        color_scheme: "light",
        reduced_motion: false,
        motion,
        settle: {
          rounds:
            firstSettle.rounds + rendererSettle.rounds +
            interactionSettle.rounds +
            widthSettle.rounds + heightSettle.rounds + fitSettle.rounds,
          stable_rounds:
            firstSettle.stableRounds + rendererSettle.stableRounds +
            interactionSettle.stableRounds +
            widthSettle.stableRounds + heightSettle.stableRounds +
            fitSettle.stableRounds,
          elapsed_ms:
            firstSettle.elapsedMs + rendererSettle.elapsedMs +
            interactionSettle.elapsedMs +
            widthSettle.elapsedMs + heightSettle.elapsedMs +
            fitSettle.elapsedMs,
        },
        network: {
          external_allowed: allowedExternalOrigins.length > 0,
          allowed_origins: allowedExternalOrigins,
          external_resources: networkGuard.external,
          blocked_requests: networkGuard.blocked,
        },
        health: captureHealth,
        readiness,
        ...(interactionReadiness
          ? { interaction_readiness: interactionReadiness }
          : {}),
        renderer_hooks: rendererHooks,
        // Wall time per capture phase, keyed by the phase names the progress
        // tracker reports. Volatile by nature: two identical captures never
        // agree on it, so nothing derived from the capture may depend on it.
        timings: progress.timings(),
        ...(interactionReport
          ? {
              interactions: {
                schema: interactionReport.schema,
                version: interactionReport.version,
                report: "interaction-report.json",
                report_sha256: interactionReportSha256,
                plan_sha256: interactionReport.plan_sha256,
                action_count: interactionReport.action_count,
              },
            }
          : {}),
      },
      documents: [{
        id: "document:0",
        url: server.publicUrl,
        node_count: snapshot.documents?.[0]?.nodes?.nodeType?.length ?? 0,
        layout_count:
          snapshot.documents?.[0]?.layout?.nodeIndex?.length ?? 0,
        paint_order: true,
        snapshot_asset: "dom-snapshot.json",
        snapshot_sha256: snapshotSha256,
      }],
      assets: [{
        id: "reference:browser",
        kind: "screenshot",
        mime_type: "image/png",
        path: "browser.png",
        sha256: sha256(screenshotBytes),
        width_px: pixels.width,
        height_px: pixels.height,
      }, {
        id: "reference:browser-static",
        kind: "screenshot",
        mime_type: "image/png",
        path: "browser-static.png",
        sha256: sha256(staticScreenshotBytes),
        width_px: pixels.width,
        height_px: pixels.height,
      }, {
        id: "reference:browser-chrome",
        kind: "chrome-screenshot",
        mime_type: "image/png",
        path: "browser-chrome.png",
        sha256: sha256(chromeBytes),
        width_px: pixels.width,
        height_px: pixels.height,
      }, {
        id: "evidence:browser-canvas-composite",
        kind: "canvas-composite-evidence",
        mime_type: "image/png",
        path: "browser-canvas-composite.png",
        sha256: sha256(canvasComposition.bytes),
        width_px: pixels.width,
        height_px: pixels.height,
        changed_pixels: canvasComposition.changedPixels,
      }, ...canvasAssets.map(({ bytes: _bytes, ...asset }) => asset)],
      semantics: {
        schema: semanticReport.schema,
        report: "semantic-report.json",
        candidate_count: semanticReport.summary.candidates,
        resolved_count: semanticReport.summary.resolved,
        unresolved_count: semanticReport.summary.unresolved,
      },
      tokens: {
        schema: tokenReport.schema,
        report: "tokens.json",
        color_count: Object.keys(tokenReport.colors).length,
        dimension_count: Object.keys(tokenReport.dimensions).length,
        string_count: Object.keys(tokenReport.strings).length,
      },
      // Which typefaces the reference pixels were actually shaped with, as
      // opposed to which the style rows asked for. A consumer comparing its own
      // text against this capture has to know whether the reference used the
      // authored family or a substitute, because measuring against a substitute
      // and "fixing" the difference makes the renderer wrong on purpose.
      platform_fonts: {
        schema: platformFontReport.schema,
        report: "platform-fonts.json",
        text_run_count: platformFontReport.summary.text_runs,
        resolved_run_count: platformFontReport.summary.resolved,
        face_count: platformFontReport.faces_by_glyph_count.length,
      },
      states: [{
        name: "default",
        reference_asset_id: "reference:browser",
      }],
      reference: {
        asset_id: "reference:browser",
        path: "browser.png",
        logical_width: captureWidth,
        logical_height: captureHeight,
        device_scale_factor: dpr,
        // Null when the frame could not be resolved, and null is meaningful:
        // it says "this capture cannot be registered", which a consumer must
        // treat as "refuse to score" rather than as zero offset.
        authored_frame: authoredFrame,
      },
    };
    await writeJson(
      path.join(outputDir, "capture.json"),
      sanitizeSnapshot(envelope, server.privatePrefix));
    process.stdout.write(`${JSON.stringify({
      ok: true,
      schema: envelope.schema,
      viewport: envelope.reference,
      semantic_candidates: semanticReport.summary.candidates,
    })}\n`);
  } catch (error) {
    error.phase = error.phase || progress.phase;
    error.browser = browser;
    const sanitized =
      sanitizeCaptureError(error, server?.privatePrefix ?? "");
    error.message = sanitized.message;
    if (sanitized.health) error.health = sanitized.health;
    throw error;
  } finally {
    cancelDeadline();
    await cleanup();
    if (activeCleanup === cleanup) activeCleanup = null;
  }
}

let activeCleanup = null;
let terminating = false;
for (const signal of ["SIGINT", "SIGTERM", "SIGHUP"]) {
  process.on(signal, async () => {
    if (terminating) return;
    terminating = true;
    try {
      await activeCleanup?.();
    } finally {
      process.exit(signal === "SIGINT" ? 130 : 143);
    }
  });
}

async function main() {
  const nodeMajor = Number(process.versions.node.split(".")[0]);
  if (!Number.isInteger(nodeMajor) || nodeMajor < 22) {
    throw new Error(
      `Node.js 22 or newer is required (found ${process.versions.node})`);
  }
  const options = parseArguments(process.argv.slice(2));
  if (options.command === "probe") {
    await runProbe(options);
    return;
  }
  if (options.command === "capture") {
    await runCapture(options);
    return;
  }
  throw new Error(
    "usage: capture.mjs probe|capture --browser <path> [options]");
}

try {
  await main();
} catch (error) {
  const sanitized = sanitizeCaptureError(error, "");
  const argv = process.argv.slice(2);
  const outputIndex = argv.indexOf("--output");
  const outputDir = outputIndex >= 0 ? argv[outputIndex + 1] : "";
  const diagnostic = {
    schema: "pulp-browser-capture-error-v1",
    code: error.code ?? "browser-capture-failed",
    phase: error.phase ?? "capture-runtime",
    message: sanitized.message,
  };
  if (sanitized.health) diagnostic.health = sanitized.health;
  if (error.browser) diagnostic.browser = error.browser;
  if (outputDir) {
    try {
      await mkdir(outputDir, { recursive: true });
      await writeJson(path.join(outputDir, "capture-error.json"), diagnostic);
    } catch {
      // stderr below remains the authoritative error channel.
    }
  }
  process.stderr.write(`${diagnostic.code}: ${diagnostic.message}\n`);
  process.exitCode = 1;
}
