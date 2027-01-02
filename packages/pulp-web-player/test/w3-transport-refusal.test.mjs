import assert from "node:assert/strict";
import { createPulpWebPlugin } from "../src/pulp-web-plugin.js";
import { createWamAdapter } from "../src/adapters/wam.js";
import { createWclapAdapter } from "../src/adapters/wclap.js";
import PulpWAM from "../src/vendor/pulp-wasm/wam-plugin.js";
const transport = (bpm, ppq) => ({ playing: true, bpm, ppq, timeSig: [4, 4] });
const base = (extra = {}) => ({
  getParameterInfo: async () => [],
  getState: async () => new Uint8Array(),
  setState: async () => {},
  destroy() {},
  ...extra,
});
// A declared unsupported adapter must not reach its setter or port.
{
  const posts = [];
  let calls = 0;
  const plugin = await createPulpWebPlugin(base({
    supportsTransport: false,
    setTransport() { calls++; posts.push("transport"); },
  }));
  assert.throws(() => plugin.setTransport(transport(90, 1)), /transport is not supported/);
  assert.equal(calls, 0);
  assert.deepEqual(posts, []);
}
// Absence of a setter must refuse even when the capability flag is missing or true.
for (const supportsTransport of [undefined, true]) {
  const posts = [];
  const plugin = await createPulpWebPlugin(base({
    ...(supportsTransport === undefined ? {} : { supportsTransport }),
    audioNode: { port: { postMessage: (msg) => posts.push(msg) } },
  }));
  assert.throws(() => plugin.setTransport(transport(140, 2)), /transport is not supported/);
  assert.deepEqual(posts, []);
}
// A custom adapter with a callable setter retains the page transport seam.
{
  const calls = [];
  const plugin = await createPulpWebPlugin(base({ setTransport: (t) => calls.push(t) }));
  plugin.setTransport(transport(90, 3));
  assert.deepEqual(calls, [transport(90, 3)]);
}
// Exercise the actual WAM adapter's conversion using only a recording instance.
const originalCreateInstance = PulpWAM.createInstance;
try {
  const posts = [];
  let destroys = 0;
  PulpWAM.createInstance = async () => ({
    descriptor: {}, audioNode: {}, parameters: [],
    getParameterInfo: async () => [],
    setParameterValue: (id, value) => posts.push({ id, value }),
    setTransport: (value) => posts.push(value),
    destroy: () => { destroys++; },
  });
  const wam = await createWamAdapter({});
  assert.equal(wam.supportsTransport, true);
  assert.throws(() => wam.setParameter(7, 0.5, 3), /atTime is not supported/);
  assert.deepEqual(posts, [], "direct WAM scheduled setter cannot write");
  wam.setParameter(7, 0.5);
  assert.deepEqual(posts.pop(), { id: 7, value: 0.5 }, "direct WAM immediate setter still writes");
  const plugin = await createPulpWebPlugin(wam);
  plugin.setTransport(transport(90, 3.5));
  plugin.setTransport(transport(140, 7.25));
  assert.deepEqual(posts, [
    { isPlaying: true, bpm: 90, positionBeats: 3.5, positionSamples: 112000,
      timeSigNumerator: 4, timeSigDenominator: 4 },
    { isPlaying: true, bpm: 140, positionBeats: 7.25, positionSamples: 149143,
      timeSigNumerator: 4, timeSigDenominator: 4 },
  ]);
  plugin.destroy();
  assert.equal(destroys, 1);
  assert.throws(() => plugin.setTransport(transport(90, 1)), /destroyed/);
  assert.equal(posts.length, 2, "destroyed player makes no transport post");
  PulpWAM.createInstance = async () => ({
    descriptor: {}, audioNode: {}, parameters: [],
    getParameterInfo: async () => [],
    destroy() {},
  });
  const missingWam = await createWamAdapter({});
  assert.equal(missingWam.supportsTransport, false);
  const missingPlugin = await createPulpWebPlugin(missingWam);
  assert.throws(() => missingPlugin.setTransport(transport(90, 1)), /transport is not supported/);
  assert.throws(() => missingWam.setTransport(transport(90, 1)), /transport is not supported/);
} finally {
  PulpWAM.createInstance = originalCreateInstance;
}
// Exercise the actual WebCLAP adapter with a recording AudioWorklet port.
const originalFetch = globalThis.fetch;
const OriginalAudioWorkletNode = globalThis.AudioWorkletNode;
try {
  const posts = [];
  globalThis.fetch = async () => ({ ok: true, arrayBuffer: async () => new ArrayBuffer(8) });
  globalThis.AudioWorkletNode = class {
    constructor() {
      this.port = {
        onmessage: null,
        postMessage: (message) => {
          posts.push(message);
          if (message.type === "load") {
            queueMicrotask(() => this.port.onmessage?.({ data: {
              type: "ready", descriptor: { name: "Test" }, params: [], sampleRate: 48000,
            } }));
          }
        },
      };
    }
    disconnect() {}
  };
  const ctx = { sampleRate: 48000, audioWorklet: { addModule: async () => {} } };
  const wclap = await createWclapAdapter(ctx, { dsp: "memory:plugin", processor: "memory:worklet" });
  assert.equal(wclap.supportsTransport, false);
  assert.throws(() => wclap.setParameter(1, 0.5, 3), /atTime is not supported/);
  assert.deepEqual(posts.map((message) => message.type), ["load"], "direct WebCLAP scheduled setter cannot write");
  wclap.setParameter(1, 0.5);
  assert.deepEqual(posts.pop(), { type: "param", id: 1, value: 0.5 }, "direct WebCLAP immediate setter still writes");
  const plugin = await createPulpWebPlugin(wclap);
  assert.throws(() => plugin.setTransport(transport(90, 3.5)), /transport is not supported/);
  assert.throws(() => wclap.setTransport(transport(140, 7.25)), /transport is not supported/);
  assert.deepEqual(posts.map((message) => message.type), ["load"]);
  plugin.destroy();
  assert.deepEqual(posts.map((message) => message.type), ["load", "destroy"]);
} finally {
  globalThis.fetch = originalFetch;
  if (OriginalAudioWorkletNode === undefined) delete globalThis.AudioWorkletNode;
  else globalThis.AudioWorkletNode = OriginalAudioWorkletNode;
}
// Explicit atTime=0 still refuses before either parameter adapter path writes.
{
  const writes = [];
  const plugin = await createPulpWebPlugin(base({
    getParameterInfo: async () => [{ id: 7, label: "Gain" }, { id: "1:2", label: "Rack Gain" }],
    supportsParameterScheduling: false,
    setParameter: (...args) => writes.push(args),
    setParameterValue: (...args) => writes.push(args),
  }));
  assert.throws(() => plugin.setParameter("7", 0.5, 0), /atTime is not supported/);
  assert.deepEqual(writes, []);
  plugin.setParameter("7", 0.5);
  assert.deepEqual(writes, [[7, 0.5, undefined]]);
  plugin.setParameter("1:2", 0.25);
  assert.deepEqual(writes.at(-1), ["1:2", 0.25, undefined], "rack IDs stay intact through the direct setter");
}
console.log("W3 transport refusal controls: ok");
