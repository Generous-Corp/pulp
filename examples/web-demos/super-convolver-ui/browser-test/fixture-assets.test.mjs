import assert from "node:assert/strict";
import { after, test } from "node:test";
import { realpathSync, writeFileSync } from "node:fs";
import { mkdir, mkdtemp, rm, symlink } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";

import { LOOPBACK_HOST } from "../../tools/local-http-security.mjs";
import { createLifecycleServer, resolveFixtureAsset, resolveLifecycleInstrument } from "./fixture-assets.mjs";
import { selectPulpUiModule } from "../pulp-ui.js";

// This is the existing Node-test entrypoint in web-plugins.yml. Import the
// shared local-server and permalink-overlay regressions here so they remain
// blocking without widening workflow ownership for this source-only fix.
await import("../../tools/local-http-security.test.mjs");
await import("../../live-kernel-spike/highlight-tokens.test.mjs");
await import("../../compiler-spike/measure/lib/serve.test.mjs");

const sourceDir = resolve(new URL("..", import.meta.url).pathname);
const buildDir = await mkdtemp(join(tmpdir(), "pulp-ui-fixture-assets-"));
writeFileSync(join(buildDir, "PulpSuperConvolverUi.js"), "fixture");
after(async () => rm(buildDir, { recursive: true, force: true }));
const fixtureRoots = { sourceDir, buildDir };

test("source-owned UI modules resolve beside pulp-ui.js", () => {
  assert.equal(
    resolveFixtureAsset("/pulp-ui.js", fixtureRoots),
    resolve(sourceDir, "pulp-ui.js"),
  );
  assert.equal(
    resolveFixtureAsset("/ir-source.js?cache=1", fixtureRoots),
    resolve(sourceDir, "ir-source.js"),
  );
});

test("generated module assets resolve from the build directory", () => {
  assert.equal(
    resolveFixtureAsset("/PulpSuperConvolverUi.js", fixtureRoots),
    realpathSync(resolve(buildDir, "PulpSuperConvolverUi.js")),
  );
});

test("fixture asset resolution rejects traversal and malformed paths", () => {
  for (const path of [
    "/../pulp-ui.js",
    "/%2e%2e%2fir-source.js",
    "/..%5cir-source.js",
    "/..",
    "/%E0%A4%A",
  ]) {
    assert.equal(resolveFixtureAsset(path, fixtureRoots), null, path);
  }
});

test("lifecycle instrument routes stay inside their designated roots", async () => {
  const roots = {
    gallery: await mkdtemp(join(tmpdir(), "pulp-lifecycle-gallery-")),
    wamBuild: await mkdtemp(join(tmpdir(), "pulp-lifecycle-wam-")),
    wclapBuild: await mkdtemp(join(tmpdir(), "pulp-lifecycle-wclap-")),
  };
  const outside = await mkdtemp(join(tmpdir(), "pulp-lifecycle-outside-"));
  const routes = [
    ["/notes/wam-dsp.js", roots.wamBuild, "CvFaceToneWorklet.js"],
    ["/notes/TestTone.wasm", roots.wclapBuild, "TestTone.wasm"],
    ["/notes/wam-processor.js", roots.gallery, "super-convolver/wam/wam-processor.js"],
    ["/notes/wam-runtime.mjs", roots.gallery, "super-convolver/wam/wam-runtime.mjs"],
  ];
  try {
    for (const [, root, relativePath] of routes) {
      const file = resolve(root, relativePath);
      await mkdir(resolve(file, ".."), { recursive: true });
      writeFileSync(file, "fixture");
    }
    for (const [route, root, relativePath] of routes) {
      assert.equal(resolveLifecycleInstrument(route, roots), realpathSync(resolve(root, relativePath)));
    }
    writeFileSync(resolve(outside, "secret.js"), "secret");
    const escaped = resolve(roots.wamBuild, "CvFaceToneWorklet.js");
    await rm(escaped);
    await symlink(resolve(outside, "secret.js"), escaped);
    assert.equal(resolveLifecycleInstrument("/notes/wam-dsp.js", roots), null);
    assert.equal(resolveLifecycleInstrument("/notes/unknown.js", roots), null);
  } finally {
    await Promise.all(Object.values(roots).concat(outside).map(path => rm(path, { recursive: true, force: true })));
  }
});

test("lifecycle HTTP requests reach the gallery index, modules and instrument aliases", async (t) => {
  const gallery = await mkdtemp(join(tmpdir(), "pulp-lifecycle-server-"));
  t.after(() => rm(gallery, { recursive: true, force: true }));
  const wam = join(gallery, "super-convolver", "wam");
  await mkdir(wam, { recursive: true });
  writeFileSync(join(wam, "index.html"), "editor");
  writeFileSync(join(wam, "wam-processor.js"), "processor");
  writeFileSync(join(wam, "wam-runtime.mjs"), "runtime");
  writeFileSync(join(gallery, "CvFaceToneWorklet.js"), "instrument");
  writeFileSync(join(gallery, "TestTone.wasm"), "tone");

  const { server, assets } = createLifecycleServer({ gallery, wamBuild: gallery, wclapBuild: gallery });
  await new Promise((resolve, reject) => {
    server.once("error", reject);
    server.listen(0, LOOPBACK_HOST, resolve);
  });
  try {
    const base = "http://" + LOOPBACK_HOST + ":" + server.address().port;
    for (const [path, body] of [
      ["/super-convolver/wam/", "editor"],
      ["/super-convolver/wam/wam-runtime.mjs", "runtime"],
      ["/notes/wam-dsp.js", "instrument"],
      ["/notes/TestTone.wasm", "tone"],
      ["/notes/wam-processor.js", "processor"],
      ["/notes/wam-runtime.mjs", "runtime"],
    ]) {
      const response = await fetch(base + path, { signal: AbortSignal.timeout(5000) });
      assert.equal(response.status, 200, path);
      assert.equal(await response.text(), body);
      assert(assets.has(path));
    }
    const missing = await fetch(base + "/missing.js", { signal: AbortSignal.timeout(5000) });
    assert.equal(missing.status, 404);
    assert.equal(await missing.text(), "missing");
    assert(!assets.has("/missing.js"));
  } finally {
    await new Promise(resolve => server.close(resolve));
  }
});

test("SIMD selection requires opt-in and browser support", (t) => {
  const scalar = "/scalar/editor.js";
  const simd = "/simd/editor.js";
  assert.equal(selectPulpUiModule(scalar), scalar);
  assert.equal(selectPulpUiModule(scalar, simd), simd);
  const validate = t.mock.method(WebAssembly, "validate", () => false);
  assert.equal(selectPulpUiModule(scalar, simd), scalar);
  assert.equal(validate.mock.callCount(), 1);
});
