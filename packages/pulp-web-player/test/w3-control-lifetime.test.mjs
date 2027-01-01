import assert from "node:assert/strict";
import PulpWAM from "../src/vendor/pulp-wasm/wam-plugin.js";
import { createWclapAdapter } from "../src/adapters/wclap.js";
import { createWamAdapter } from "../src/adapters/wam.js";
import { createPulpWebPlugin } from "../src/pulp-web-plugin.js";
let lastNode;
class Node {
  constructor(_ctx, _name, options) {
    this.options = options;
    this.messages = [];
    this.port = {
      postMessage: (message) => this.messages.push(message),
      close: () => { this.closed = true; },
    };
    lastNode = this;
  }
  disconnect() { this.disconnected = true; }
}
globalThis.AudioWorkletNode = Node;
const ctx = { sampleRate: 48000, audioWorklet: { addModule: async () => {} } };
const originalCreateInstance = PulpWAM.createInstance;
try {
  const midi = [];
  PulpWAM.createInstance = async () => ({
    descriptor: {}, audioNode: {}, getParameterInfo: async () => [],
    scheduleMidi: (...args) => midi.push(args), sendSysex: (...args) => midi.push(args), destroy() {},
  });
  const adapter = await createWamAdapter(ctx);
  const plugin = await createPulpWebPlugin(adapter);
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xc0, 5]), 10), /not supported/);
  assert.deepEqual(midi, [], "future MIDI refuses before the WAM port");
  plugin.sendMidi(new Uint8Array([0xc0, 5]));
  assert.deepEqual(midi, [[0xc0, 5, 0, 0]], "two-byte Program Change reaches WAM");
  plugin.destroy();
} finally { PulpWAM.createInstance = originalCreateInstance; }
const paramCalls = [];
let sealedDestroys = 0;
const sealed = Object.seal({
  getParameterInfo: async () => [{ id: 7, label: "Gain", minValue: -1, maxValue: 1, defaultValue: 0 }],
  setParameterValue: (...args) => paramCalls.push(args),
  destroy() { sealedDestroys++; },
});
const page = await createPulpWebPlugin(sealed);
assert.deepEqual(page.parameters[0].id, "7", "numeric metadata becomes a stable page id");
page.setParameter("7", 0.5);
assert.deepEqual(paramCalls, [[7, 0.5]]);
page.destroy(); page.destroy();
assert.equal(sealedDestroys, 1, "sealed adapter is disposed once without mutation");
const originalFetch = globalThis.fetch;
try {
  globalThis.fetch = async () => ({ ok: true, arrayBuffer: async () => new ArrayBuffer(8) });
  globalThis.AudioWorkletNode = class extends Node {
    constructor(...args) {
      super(...args);
      queueMicrotask(() => this.port.onmessage?.({ data: {
        type: "ready", descriptor: { name: "Test", hasState: true }, params: [],
      } }));
    }
  };
  const adapter = await createWclapAdapter(ctx, { dsp: "memory:plugin", processor: "memory:worklet" });
  const node = lastNode;
  const plugin = await createPulpWebPlugin(adapter);
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xc0, 5]), 10), /not supported/);
  assert.deepEqual(node.messages.map((m) => m.type), ["load"], "future MIDI refuses before WebCLAP port");
  plugin.sendMidi(new Uint8Array([0xc0, 5]));
  assert.deepEqual(node.messages.at(-1).bytes, [0xc0, 5], "two-byte Program Change reaches WebCLAP");
  const wait = adapter.getState();
  const token = node.messages.at(-1).token;
  node.port.onmessage({ data: { type: "setStateResult", token, ok: true } });
  assert.equal(node.messages.at(-1).type, "getState", "wrong reply leaves state request pending");
  node.port.onmessage({ data: { type: "stateResult", token, bytes: [0x50, 0x4c, 0x53, 0x54] } });
  assert.deepEqual(await Promise.race([wait, new Promise((_, reject) => setTimeout(() => reject(new Error("plain byte-array state reply did not resolve")), 50))]),
    new Uint8Array([0x50, 0x4c, 0x53, 0x54]), "shipped state reply preserves nonempty bytes");
  const sparse = adapter.getState();
  const sparseToken = node.messages.at(-1).token;
  node.port.onmessage({ data: { type: "stateResult", token: sparseToken, bytes: [0x50, , 0x53] } });
  let sparseResolved = false;
  sparse.then(() => { sparseResolved = true; }, () => {});
  await Promise.resolve();
  assert.equal(sparseResolved, false, "a missing byte cannot become a fabricated zero");
  const malformed = adapter.getState();
  const badToken = node.messages.at(-1).token;
  node.port.onmessage({ data: { type: "stateResult", token: badToken, bytes: [256] } });
  plugin.destroy();
  await assert.rejects(sparse, /destroyed/);
  await assert.rejects(malformed, /destroyed/, "invalid byte values cannot settle a state request");
  assert.equal(node.closed, true);
  await assert.rejects(adapter.getState(), /destroyed/);
} finally {
  globalThis.fetch = originalFetch;
  globalThis.AudioWorkletNode = Node;
}
console.log("W3 page API, MIDI and WebCLAP request controls: ok");
