// self-test.mjs: judging the probe block, and catching what WebGPU rejects.
//
// Kept out of gpu-worker.mjs so it can be tested without a browser or a GPU.

const TOLERANCE = 1e-3;
const SILENCE = 1e-4;

/**
 * Judge the probe block. `out` must equal `probe` (planar, `blockSize` frames per
 * channel), unless a kernel's WGSL was replaced (`overridden`): then the output
 * only has to be finite and audible.
 *
 * @returns {string|null} a `selftest-mismatch:…` reason, or null when it passes.
 */
export function judgeProbe(probe, out, blockSize, overridden = false) {
  let worst = 0, peak = 0, nonFinite = 0, zeros = 0, firstBad = -1;
  for (let i = 0; i < probe.length; i++) {
    const v = out[i];
    if (!Number.isFinite(v)) { nonFinite++; continue; }
    if (v === 0) zeros++;
    const error = Math.abs(v - probe[i]);
    peak = Math.max(peak, Math.abs(v));
    worst = Math.max(worst, error);
    if (firstBad < 0 && !(error < TOLERANCE)) firstBad = i;
  }
  if (nonFinite > 0)
    return "selftest-mismatch:" + nonFinite + " nonfinite samples came back from the GPU";
  if (overridden) {
    // A replaced kernel that produced SILENCE is a broken shader, not a valid edit.
    if (peak > SILENCE) return null;
    return "selftest-mismatch:the overridden kernel produced silence (peak " +
           peak.toExponential(2) + "), so the WGSL edit almost certainly does not compile";
  }
  if (firstBad < 0) return null;
  const where = "channel " + Math.floor(firstBad / blockSize) + " frame " + (firstBad % blockSize);
  return "selftest-mismatch:max |wet-dry| = " + worst.toExponential(2) +
         ", first wrong sample at " + where +
         " (expected " + probe[firstBad].toPrecision(4) + ", got " + out[firstBad].toPrecision(4) + ")" +
         (zeros === probe.length ? ", every sample is zero so the GPU work did not run" : "");
}

/**
 * Run `body` and, if it throws, say whether WebGPU rejected something meanwhile.
 *
 * A rejected command buffer does not fail the call that submitted it: the work
 * never runs, the readback returns zeros, and the only trace is an error the page
 * must ask for. Without this a rejected command looks like wrong audio. A body
 * that succeeds is never failed by a captured error.
 */
export async function withGpuErrors(device, body) {
  device.pushErrorScope("validation");
  let result, failure = null;
  try {
    result = await body();
  } catch (e) {
    failure = e;
  }
  const error = await device.popErrorScope().catch(() => null);   // rejects on a lost device
  if (!failure) {
    if (error) console.warn("WebGPU rejected a command during bring-up: " + error.message);
    return result;
  }
  if (!error) throw failure;
  throw new Error("gpu-validation:" + error.message + " [" + ((failure && failure.message) || failure) + "]");
}
