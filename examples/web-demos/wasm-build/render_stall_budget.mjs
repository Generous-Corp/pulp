// Load-relative "did a parameter change stall the render thread?" check.
//
// An absolute wall-clock budget (worst render call < one quantum) measures the
// CI machine's scheduler as much as the plugin: a shared runner preempts a
// process for several milliseconds at random, so the same code passes and fails
// on identical audio. This check asks the question the budget stood in for: does
// a parameter change make the render thread run long?
//
// A stall is a render call that takes far longer than this run's own typical
// call, so a uniformly slow or busy machine scales the threshold with it. A
// blocking rebuild stalls the call that follows every change; scheduler noise
// lands on unrelated calls. The verdict therefore counts the changes whose
// following window of calls contains a stall, not the single worst call.

/** Median of a non-empty array of numbers. */
export function median(values) {
  const s = Array.from(values).sort((a, b) => a - b);
  const mid = s.length >> 1;
  return s.length % 2 ? s[mid] : 0.5 * (s[mid - 1] + s[mid]);
}

/**
 * @param {number[]} durationsMs  wall time of each render call, in call order
 * @param {number[]} triggerCalls indices of the first call made after each change
 * @param {object}   [opts]
 * @param {number}   [opts.stallFactor=8]    a call is a stall above this many medians
 * @param {number}   [opts.minStallMs=0]     floor under the threshold (e.g. one quantum)
 * @param {number}   [opts.hardCeilingFactor=5] a call over this many minStallMs counts as a
 *                                           stall whatever the median (it still has to
 *                                           follow a change, and enough changes, to fail
 *                                           the run, so one preempted call cannot), and a median over
 *                                           minStallMs fails the run outright (a loop
 *                                           that is uniformly blocked has no outlier)
 * @param {number}   [opts.window=4]         calls after a change that the change owns
 * @param {number}   [opts.maxAffectedFraction=0.5] changes allowed to own a stall
 * @param {number}   [opts.severeAllowanceFraction=0.1] calls over the ceiling ANYWHERE in the run (not
 *                                           only just after a change: a sliced rebuild can block
 *                                           at its final swap) may number at most max(2, this
 *                                           fraction of the changes)
 * @returns {{ok:boolean, medianMs:number, thresholdMs:number, triggers:number,
 *            affected:number, severeCalls:number, worstMs:number}}
 */
export function judgeRenderStalls(durationsMs, triggerCalls, opts = {}) {
  const { stallFactor = 8, minStallMs = 0, window = 4, maxAffectedFraction = 0.5,
          hardCeilingFactor = 5, severeAllowanceFraction = 0.1 } = opts;
  if (!durationsMs.length || !triggerCalls.length) {
    throw new Error("judgeRenderStalls needs at least one render call and one trigger");
  }
  const medianMs = median(durationsMs);
  const hardCeilingMs = minStallMs > 0 ? hardCeilingFactor * minStallMs : Infinity;
  const thresholdMs = Math.min(Math.max(stallFactor * medianMs, minStallMs), hardCeilingMs);
  const uniformlySlow = minStallMs > 0 && medianMs > minStallMs;
  let affected = 0;
  for (const start of triggerCalls) {
    const end = Math.min(start + window, durationsMs.length);
    for (let i = start; i < end; i++) {
      if (durationsMs[i] > thresholdMs) { affected++; break; }
    }
  }
  let worstMs = 0, severeCalls = 0;
  for (const d of durationsMs) {
    worstMs = Math.max(worstMs, d);
    if (d > hardCeilingMs) severeCalls++;
  }
  const severeOk = severeCalls <= Math.max(2, severeAllowanceFraction * triggerCalls.length);
  return {
    ok: !uniformlySlow && severeOk && affected <= maxAffectedFraction * triggerCalls.length,
    medianMs, thresholdMs, uniformlySlow, severeCalls, triggers: triggerCalls.length, affected, worstMs,
  };
}
