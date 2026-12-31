import { test } from "node:test";
import assert from "node:assert/strict";
import { judgeProbe, withGpuErrors } from "./self-test.mjs";

const BLOCK = 4;
const probe = Float32Array.from([0, 0.25, 0.5, 0.75, 1, 0.5, 0.25, 0.125]);

function deviceReporting(message) {
  let depth = 0;
  return {
    get depth() { return depth; },
    pushErrorScope(filter) { assert.equal(filter, "validation"); depth++; },
    async popErrorScope() { depth--; return message ? { message } : null; },
  };
}

test("identical samples pass, and so does an error below the tolerance", () => {
  assert.equal(judgeProbe(probe, probe, BLOCK), null);
  assert.equal(judgeProbe(probe, probe.map((v) => v + 5e-4), BLOCK), null);
});

test("a wrong sample is named by channel, frame, expected and actual value", () => {
  const out = probe.slice();
  out[5] = 0.75;
  const reason = judgeProbe(probe, out, BLOCK);
  assert.match(reason, /^selftest-mismatch:max \|wet-dry\| = 2\.50e-1/);
  assert.match(reason, /channel 1 frame 1 \(expected 0\.5000, got 0\.7500\)/);
  assert.doesNotMatch(reason, /did not run/);
});

test("an all-zero block says the GPU work did not run", () => {
  assert.match(judgeProbe(probe, new Float32Array(8), BLOCK), /channel 0 frame 1 .*did not run/);
});

test("nonfinite samples fail, with or without a replaced kernel", () => {
  const out = probe.slice();
  out[2] = NaN;
  assert.match(judgeProbe(probe, out, BLOCK), /1 nonfinite/);
  assert.match(judgeProbe(probe, out, BLOCK, true), /1 nonfinite/);
});

test("a replaced kernel may change the samples but not silence them", () => {
  assert.equal(judgeProbe(probe, probe.map((v) => v * 0.5), BLOCK, true), null);
  assert.match(judgeProbe(probe, new Float32Array(8), BLOCK, true), /produced silence/);
});

test("a rejected command is reported as such, with the symptom after it", async () => {
  const device = deviceReporting("endOfPassWriteIndex (4294967295) is too large");
  await assert.rejects(
    withGpuErrors(device, async () => { throw new Error("selftest-mismatch:zeros"); }),
    { message: "gpu-validation:endOfPassWriteIndex (4294967295) is too large [selftest-mismatch:zeros]" });
  assert.equal(device.depth, 0);
});

test("a failure WebGPU had no part in keeps its own reason", async () => {
  const device = deviceReporting(null);
  await assert.rejects(withGpuErrors(device, async () => { throw new Error("worker-timeout"); }),
                       { message: "worker-timeout" });
  assert.equal(device.depth, 0);
});

test("a body that succeeds returns its value, and a rejected command is logged", async (t) => {
  const warn = t.mock.method(console, "warn", () => {});
  const device = deviceReporting("unrelated");
  assert.equal(await withGpuErrors(device, async () => 7), 7);
  assert.equal(device.depth, 0);
  assert.match(warn.mock.calls[0].arguments[0], /unrelated/);
});
