import { readFile } from "node:fs/promises";
import { createServer } from "node:http";
import { extname } from "node:path";
import { canonicalRoot, decodeLocalRequestPath, resolveCanonicalAsset, sendFixedText }
  from "../../tools/local-http-security.mjs";

export function resolveFixtureAsset(requestUrl, { sourceDir, buildDir }) {
  const requestPath = decodeLocalRequestPath(requestUrl);
  if (!requestPath || requestPath.segments.length !== 1) return null;
  const [name] = requestPath.segments;
  if (extname(name) === ".js") {
    const sourceFile = resolveCanonicalAsset(canonicalRoot(sourceDir), [name]);
    if (sourceFile) return sourceFile;
  }
  return resolveCanonicalAsset(canonicalRoot(buildDir), [name]);
}

// SuperConvolver is an effect. Exercise MIDI input through the test instruments
// in the same audio context and adapter factory as the effect.
const instruments = new Map([
  ["/notes/wam-dsp.js", ["wamBuild", ["CvFaceToneWorklet.js"]]],
  ["/notes/TestTone.wasm", ["wclapBuild", ["TestTone.wasm"]]],
  ["/notes/wam-processor.js", ["gallery", ["super-convolver", "wam", "wam-processor.js"]]],
  ["/notes/wam-runtime.mjs", ["gallery", ["super-convolver", "wam", "wam-runtime.mjs"]]],
]);

export function resolveLifecycleInstrument(pathname, roots) {
  const route = instruments.get(pathname);
  if (!route) return null;
  const [root, segments] = route;
  return resolveCanonicalAsset(roots[root], segments);
}

export function createLifecycleServer(roots) {
  for (const path of instruments.keys()) {
    if (!resolveLifecycleInstrument(path, roots)) throw new Error("missing " + path);
  }
  const mime = { ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript",
    ".wasm": "application/wasm", ".css": "text/css", ".woff2": "font/woff2" };
  // Worklet module imports can be invisible to Playwright page response events.
  // Each page is run in isolation, so count successful loads at the fixture server.
  const assets = new Set();
  const server = createServer(async (req, res) => {
    try {
      const url = decodeLocalRequestPath(req.url);
      const file = url && (instruments.has(url.pathname)
        ? resolveLifecycleInstrument(url.pathname, roots)
        : resolveCanonicalAsset(roots.gallery, url.segments, { indexFile: "index.html" }));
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
  return { server, assets };
}
