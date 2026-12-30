import { extname } from "node:path";
import { canonicalRoot, decodeLocalRequestPath, resolveCanonicalAsset } from "../../tools/local-http-security.mjs";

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

export function resolveLifecycleInstrument(pathname, { gallery, wamBuild, wclapBuild }) {
  const routes = new Map([
    ["/notes/wam-dsp.js", [wamBuild, ["CvFaceToneWorklet.js"]]],
    ["/notes/TestTone.wasm", [wclapBuild, ["TestTone.wasm"]]],
    ["/notes/wam-processor.js", [gallery, ["super-convolver", "wam", "wam-processor.js"]]],
    ["/notes/wam-runtime.mjs", [gallery, ["super-convolver", "wam", "wam-runtime.mjs"]]],
  ]);
  const route = routes.get(pathname);
  if (!route) return null;
  return resolveCanonicalAsset(canonicalRoot(route[0]), route[1]);
}
