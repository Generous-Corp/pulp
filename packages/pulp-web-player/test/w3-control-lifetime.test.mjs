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
  const lateWrites = [];
  const wamInstance = {
    descriptor: { hasAudioInput: true, hasAudioOutput: true }, audioNode: {}, parameters: [],
    getParameterInfo: async () => [], setParameterValue: (...args) => lateWrites.push(args),
    scheduleMidi: (...args) => midi.push(args), sendSysex: (...args) => midi.push(args), destroy() {},
  };
  PulpWAM.createInstance = async () => wamInstance;
  const adapter = await createWamAdapter(ctx);
  const plugin = await createPulpWebPlugin(adapter);
  assert.deepEqual(plugin.parameters, [], "an actual empty WAM catalog remains valid");
  assert.deepEqual(adapter.channels, { inputs: null, outputs: null }, "unknown WAM widths are not fabricated");
  wamInstance.parameters = [{ id: 7, label: "Late Gain", minValue: 0, maxValue: 1 }];
  assert.equal(plugin.parameters[0]?.id, "7", "a later WAM catalog becomes visible");
  plugin.setParameter("7", 0.75);
  assert.deepEqual(lateWrites, [[7, 0.75]], "a later WAM parameter remains writable");
  wamInstance.descriptor.inputChannels = 1; wamInstance.descriptor.outputChannels = 2;
  assert.deepEqual(adapter.channels, { inputs: 1, outputs: 2 }, "declared WAM widths are preserved");
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xc0, 5]), 10), /not supported/);
  assert.deepEqual(midi, [], "future MIDI refuses before the WAM port");
  plugin.sendMidi(new Uint8Array([0xc0, 5]));
  assert.deepEqual(midi, [[0xc0, 5, 0, 0]], "two-byte Program Change reaches WAM");
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xf0, 0x90, 0xf7])), /SysEx|seven-bit/);
  assert.deepEqual(midi, [[0xc0, 5, 0, 0]], "invalid SysEx cannot reach WAM");
  plugin.destroy();
} finally { PulpWAM.createInstance = originalCreateInstance; }
const paramCalls = [];
let sealedDestroys = 0;
const sealed = Object.seal({
  getParameterInfo: async () => [{ id: 7, label: "Gain", minValue: -1, maxValue: 1, defaultValue: 0 }, { id: "1:2", label: "Rack Gain" }],
  setParameterValue: (...args) => paramCalls.push(args),
  destroy() { sealedDestroys++; },
});
const page = await createPulpWebPlugin(sealed);
assert.deepEqual(page.parameters[0].id, "7", "numeric metadata becomes a stable page id");
page.setParameter("7", 0.5);
page.setParameter("1:2", 0.25);
assert.deepEqual(paramCalls, [[7, 0.5], ["1:2", 0.25]], "rack IDs stay intact through the legacy setter");
page.destroy(); page.destroy();
assert.equal(sealedDestroys, 1, "sealed adapter is disposed once without mutation");
await assert.rejects(page.getState(), /destroyed/, "state reads reject asynchronously after disposal");
const stepPage = await createPulpWebPlugin({
  getParameterInfo: async () => [{ id: 1, steps: 8 }, { id: 2, step: 0.25 }],
  destroy() {},
});
assert.equal(stepPage.parameters[0].steps, 8, "explicit steps metadata survives mapping");
assert.equal(stepPage.parameters[1].steps, 0.25, "step increments survive mapping");
stepPage.destroy();
const customMidi = [];
const custom = await createPulpWebPlugin({
  getParameterInfo: async () => [],
  scheduleMidi: (...args) => customMidi.push(["midi", ...args]),
  sendSysex: (bytes, offset) => customMidi.push(["sysex", [...bytes], offset]),
  destroy() {},
});
custom.sendMidi(new Uint8Array([0xc0, 5]));
custom.sendMidi(new Uint8Array([0xf0, 0x7d, 0xf7]));
assert.deepEqual(customMidi, [["midi", 0xc0, 5, 0, 0], ["sysex", [0xf0, 0x7d, 0xf7], 0]],
  "custom HostAdapter sends immediate MIDI without an optional sendMidi method");
assert.throws(() => custom.sendMidi(new Uint8Array([0x90, 60, 100]), 3), /atTime is not supported/);
assert.equal(customMidi.length, 2);
custom.destroy();
const originalFetch = globalThis.fetch;
const originalSetTimeout = globalThis.setTimeout;
const timerDelays = [];
try {
  globalThis.setTimeout = (fn, delay, ...args) => {
    timerDelays.push(delay);
    return originalSetTimeout(fn, delay, ...args);
  };
  globalThis.fetch = async () => ({ ok: true, arrayBuffer: async () => new ArrayBuffer(8) });
  globalThis.AudioWorkletNode = class extends Node {
    constructor(...args) {
      super(...args);
      queueMicrotask(() => this.port.onmessage?.({ data: {
        type: "ready", descriptor: { name: "Test", hasState: true, hasAudioInput: true, hasAudioOutput: true }, params: [],
      } }));
    }
  };
  const adapter = await createWclapAdapter(ctx, { dsp: "memory:plugin", processor: "memory:worklet" });
  assert.ok(timerDelays.includes(60000), "startup has its own longer deadline");
  assert.deepEqual(adapter.channels, { inputs: null, outputs: null },
    "WebCLAP cannot fabricate bus widths from the host node configuration");
  const node = lastNode;
  const plugin = await createPulpWebPlugin(adapter);
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xc0, 5]), 10), /not supported/);
  assert.deepEqual(node.messages.map((m) => m.type), ["load"], "future MIDI refuses before WebCLAP port");
  plugin.sendMidi(new Uint8Array([0xc0, 5]));
  assert.deepEqual(node.messages.at(-1).bytes, [0xc0, 5], "two-byte Program Change reaches WebCLAP");
  assert.throws(() => plugin.sendMidi(new Uint8Array([0xf0, 0x90, 0xf7])), /SysEx|seven-bit/);
  assert.equal(node.messages.at(-1).type, "midi", "invalid SysEx cannot reach WebCLAP");
  const wait = adapter.getState();
  assert.ok(timerDelays.includes(5000), "state requests retain their shorter deadline");
  const token = node.messages.at(-1).token;
  node.port.onmessage({ data: { type: "setStateResult", token, ok: true } });
  assert.equal(node.messages.at(-1).type, "getState", "wrong reply leaves state request pending");
  node.port.onmessage({ data: { type: "stateResult", token, bytes: [0x50, 0x4c, 0x53, 0x54] } });
  assert.deepEqual(await Promise.race([wait, new Promise((_, reject) => setTimeout(() => reject(new Error("plain byte-array state reply did not resolve")), 50))]),
    new Uint8Array([0x50, 0x4c, 0x53, 0x54]), "shipped state reply preserves nonempty bytes");
  const accepted = plugin.setState(new Uint8Array([1, 2]));
  node.port.onmessage({ data: { type: "setStateResult", token: node.messages.at(-1).token, ok: true } });
  await accepted;
  const refused = plugin.setState(new Uint8Array([3, 4]));
  node.port.onmessage({ data: { type: "setStateResult", token: node.messages.at(-1).token, ok: false, error: null } });
  await assert.rejects(refused, /refused|failed/, "worklet refusal cannot report a restored preset");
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
  globalThis.setTimeout = originalSetTimeout;
  globalThis.AudioWorkletNode = Node;
}
console.log("W3 page API, MIDI and WebCLAP request controls: ok");
