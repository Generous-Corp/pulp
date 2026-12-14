// Synthetic checks for render_stall_budget.mjs: the verdict must ignore a busy
// machine and scheduler noise, and must still fail on a blocking rebuild.
//
// Usage: node render_stall_budget.test.mjs

import { judgeRenderStalls } from "./render_stall_budget.mjs";

let failed = 0;
const check = (name, ok, detail = "") => {
  console.log(`  ${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  " + detail}`);
  if (!ok) failed++;
};

// Same shape as the runner's Size sweep: 41 changes, 24 calls each.
const STEPS = 41, CALLS = 24, QUANTUM_MS = 2.667;
let seed = 12345;
const rand = () => ((seed = (seed * 1664525 + 1013904223) >>> 0) / 2 ** 32);

function sweep({ scale = 1, noise = 0, blockingMs = 0 }) {
  const d = [], triggers = [];
  for (let s = 0; s < STEPS; s++) {
    triggers.push(d.length);
    for (let b = 0; b < CALLS; b++) {
      let t = (0.25 + 0.05 * rand()) * scale;
      if (b === 0 && blockingMs) t += blockingMs * scale;      // rebuild in one callback
      if (rand() < noise) t += (4 + 8 * rand());                // scheduler preemption, ms
      d.push(t);
    }
  }
  return [d, triggers];
}
const judge = (d, t) => judgeRenderStalls(d, t, { minStallMs: QUANTUM_MS });

{
  const [d, t] = sweep({});
  check("quiet machine, sliced rebuild passes", judge(d, t).ok);
}
{
  const [d, t] = sweep({ scale: 6 });
  const v = judge(d, t);
  check("machine 6x slower across the board still passes", v.ok, JSON.stringify(v));
}
{
  const [d, t] = sweep({ noise: 0.03 });
  const v = judge(d, t);
  check("3% random preemption spikes (4-12 ms) do not fail", v.ok, JSON.stringify(v));
}
{
  const [d, t] = sweep({ blockingMs: 15 });
  const v = judge(d, t);
  check("blocking 15 ms rebuild fails on a quiet machine", !v.ok, JSON.stringify(v));
}
{
  const [d, t] = sweep({ scale: 6, blockingMs: 15, noise: 0.03 });
  const v = judge(d, t);
  check("blocking rebuild still fails on a loaded, noisy machine", !v.ok, JSON.stringify(v));
}
{
  const [d, t] = sweep({ blockingMs: 15 });
  const legacy = Math.max(...d) < QUANTUM_MS;
  check("control: the absolute budget this replaces also fails the blocking case", !legacy);
  const [d2, t2] = sweep({ noise: 0.03 });
  check("control: the absolute budget fails a sliced rebuild under noise (the flake)",
        !(Math.max(...d2) < QUANTUM_MS));
}
{
  // Every call blocked: no outlier, so a median-relative threshold alone passes it.
  const d = new Array(STEPS * CALLS).fill(15);
  const t = Array.from({ length: STEPS }, (_, s) => s * CALLS);
  const v = judge(d, t);
  check("uniformly blocked loop (every call 15 ms) fails", !v.ok, JSON.stringify(v));
  const rel = judgeRenderStalls(d, t, { minStallMs: 0 });
  check("control: without the absolute guard the same loop passes", rel.ok, JSON.stringify(rel));
}
{
  // Calls that are slow but individually under the ceiling, with the median over the quantum.
  const d = new Array(STEPS * CALLS).fill(4);
  const t = Array.from({ length: STEPS }, (_, s) => s * CALLS);
  check("uniformly slower than real time (4 ms vs 2.667 ms quantum) fails", !judge(d, t).ok);
}
{
  // Median just under the quantum: 8x the median alone would put the threshold above the
  // 15 ms blocking rebuild and hide it. The ceiling (5 quanta, 13.3 ms) must still catch it.
  for (const med of [1.9, 2.3, 2.6]) {
    const d = new Array(STEPS * CALLS).fill(med);
    const t = Array.from({ length: STEPS }, (_, s) => s * CALLS);
    for (const i of t) d[i] = 15;
    const v = judge(d, t);
    check(`blocking 15 ms call on every change is caught at median ${med} ms`, !v.ok, JSON.stringify(v));
    const loose = judgeRenderStalls(d, t, { minStallMs: QUANTUM_MS, hardCeilingFactor: 8 });
    check(`control: a ceiling of 8 quanta misses it at median ${med} ms`, loose.ok || med > 2.6, JSON.stringify(loose));
  }
}
{
  // A sliced rebuild that blocks at its final swap, well after the window that follows the change.
  for (const late of [10, 23]) {
    const [d, t] = sweep({});
    for (const i of t) d[i + late] = 15;
    const v = judge(d, t);
    check(`a 15 ms call ${late} calls after every change fails`, !v.ok, JSON.stringify(v));
    const noWindowOnly = judgeRenderStalls(d, t, { minStallMs: QUANTUM_MS, severeAllowanceFraction: 10, maxRepeatFraction: 10 });
    check(`control: the window alone misses it (late=${late})`, noWindowOnly.ok, JSON.stringify(noWindowOnly));
  }
  const [d, t] = sweep({ noise: 0.03 });
  d[100] = 20; d[500] = 20;
  check("two isolated 20 ms preemptions in a noisy run do not fail", judge(d, t).ok);
}
{
  // Below the ceiling (10 ms vs 13.3 ms) but recurring at the same offset after every change.
  for (const late of [10, 17]) {
    const [d, t] = sweep({});
    for (const i of t) d[i + late] = 10;
    const v = judge(d, t);
    check(`a 10 ms call ${late} calls after every change fails (recurring offset)`, !v.ok, JSON.stringify(v));
    const noRepeat = judgeRenderStalls(d, t, { minStallMs: QUANTUM_MS, maxRepeatFraction: 10 });
    check(`control: without the recurrence check it passes (late=${late})`, noRepeat.ok, JSON.stringify(noRepeat));
  }
  for (const noise of [0.03, 0.08]) {
    const [d, t] = sweep({ noise });
    const v = judge(d, t);
    check(`busy-runner spikes at unrelated offsets still pass (noise ${noise})`, v.ok, JSON.stringify(v));
  }
}
{
  let threw = false;
  try { judgeRenderStalls([], []); } catch { threw = true; }
  check("empty input is refused rather than read as a pass", threw);
}

if (failed) { console.error(`${failed} check(s) failed`); process.exit(1); }
console.log("render_stall_budget: all checks passed");
