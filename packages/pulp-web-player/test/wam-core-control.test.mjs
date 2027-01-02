import assert from "node:assert/strict";
import PulpWAM from "../src/vendor/pulp-wasm/wam-plugin.js";
import { createWamAdapter } from "../src/adapters/wam.js";
import { makeWamAudioPorts, queueWamControlMessage, validWamControlMessage } from "../src/vendor/pulp-wasm/wam-runtime.mjs";

globalThis.self = { location: { href: "http://localhost/" } };
let descriptor = { type: "descriptor", json: JSON.stringify({ inputChannels: 2, outputChannels: 2 }) };
let lastNode;
class Node {
  constructor(_ctx, _name, options) {
    this.options = options;
    this.messages = [];
    this.port = { postMessage: (message) => this.messages.push(message),
      close: () => { this.closed = true; } };
    lastNode = this;
    if (descriptor) queueMicrotask(() => this.port.onmessage?.({ data: descriptor }));
  }
  disconnect() { this.disconnected = true; }
}
globalThis.AudioWorkletNode = Node;
const ctx = { audioWorklet: { addModule: async () => {} } };

const wam = await PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js" });
assert.equal(lastNode.options.outputChannelCount[0], 2, "legacy physical bus remains stereo");
assert.equal(lastNode.options.channelCountMode, undefined,
  "default input negotiation preserves a mono source without speaker upmix");
assert.equal(lastNode.options.channelCount, undefined, "legacy input channel count remains browser-negotiated");
const parameterIds = JSON.parse('[{"id":"12"},{"id":"4:23"}]').map((p) => p.id);
for (const id of parameterIds) {
  wam.setParameterValue(id, 0.5);
  assert.equal(validWamControlMessage(lastNode.messages.at(-1)), true, "host parameter write passes validation");
  const read = wam.getParameterValue(id);
  const message = lastNode.messages.at(-1);
  assert.equal(validWamControlMessage(message), true, "host parameter read passes validation");
  wam._onMessage({ type: "paramValue", reqId: message.reqId, value: 0.5 });
  assert.equal(await read, 0.5);
}
wam.scheduleMidi(0xc0, 5);
assert.equal(validWamControlMessage(lastNode.messages.at(-1)), true, "two-byte MIDI is accepted");
wam.sendSysex([0xf0, 0x7d, 0xf7]);
assert.equal(validWamControlMessage(lastNode.messages.at(-1)), true, "array-like SysEx is accepted");
assert.equal(validWamControlMessage({ type: "setState", data: [1, 2] }), true, "legacy array state is accepted");
assert.equal(validWamControlMessage({ type: "param", id: "1:2:3", value: 0 }), false);
assert.equal(validWamControlMessage({ type: "param", id: "1".repeat(1025), value: 0 }), false);
assert.equal(validWamControlMessage({ type: "sysex", data: new Array(1024 * 1024 + 1) }), false);
assert.equal(validWamControlMessage({ type: "sysex", data: new DataView(new ArrayBuffer(3)) }), false);
assert.equal(validWamControlMessage({ type: "setState", data: new Uint8Array([1, 2]).buffer }), true);
const arrayQueue = [];
assert.equal(queueWamControlMessage(arrayQueue, { type: "setState", data: new Array(2 * 1024 * 1024) }), true);
assert.equal(arrayQueue[0].data.byteLength, 2 * 1024 * 1024, "queued arrays become owned bytes");
assert.equal(queueWamControlMessage(arrayQueue, { type: "setState", data: new Uint8Array(14 * 1024 * 1024) }), true);
assert.equal(queueWamControlMessage(arrayQueue, { type: "sysex", data: [0xf0, 0xf7] }), false,
  "array-like payloads count toward the queue byte limit");
const retainedQueue = [];
const extraPayload = new Uint8Array(17 * 1024 * 1024);
assert.equal(queueWamControlMessage(retainedQueue, { type: "reset", extraPayload }), true);
assert.deepEqual(retainedQueue[0], { type: "reset" }, "extra message properties are not retained");
for (const type of ["setState", "sysex"]) {
  assert.equal(queueWamControlMessage(retainedQueue, { type, data: { 0: extraPayload, length: 1 } }), false,
    "nested array-like values cannot hide retained payloads");
  const data = new Uint8Array([1, 2]);
  data.extraPayload = extraPayload;
  assert.equal(queueWamControlMessage(retainedQueue, { type, data, extraPayload }), true);
  const retained = retainedQueue.at(-1);
  assert.equal(retained.extraPayload, undefined);
  assert.equal(retained.data.extraPayload, undefined);
  assert.notEqual(retained.data.buffer, data.buffer, "the queue owns its byte buffer");
  data[0] = 9;
  assert.deepEqual([...retained.data], [1, 2]);
}
assert.equal(queueWamControlMessage(retainedQueue, {
  type: "transport", isPlaying: extraPayload, bpm: 120, positionBeats: 0,
  positionSamples: 0, timeSigNumerator: 4, timeSigDenominator: 4,
}), true);
assert.equal(retainedQueue.at(-1).isPlaying, true, "transport retains a boolean only");
const state = wam.getState();
const reqId = lastNode.messages.at(-1).reqId;
wam._onMessage({ type: "paramValue", reqId, value: 8 });
assert.equal(wam._pending.size, 1, "a parameter reply cannot resolve getState");
wam._onMessage({ type: "state", reqId, data: new Uint8Array([1, 2]) });
assert.deepEqual(await state, new Uint8Array([1, 2]));
await wam.setState([1, 2]);
assert.deepEqual(lastNode.messages.at(-1).data, new Uint8Array([1, 2]), "array state is normalized");
await wam.setState(new Uint8Array([3, 4]).buffer);
assert.deepEqual(lastNode.messages.at(-1).data, new Uint8Array([3, 4]), "ArrayBuffer state is normalized");
const smallView = new Uint8Array(new ArrayBuffer(16 * 1024 * 1024 + 1), 1, 2);
await wam.setState(smallView);
assert.equal(lastNode.messages.at(-1).data.buffer.byteLength, 2, "state does not post a larger backing buffer");
assert.equal(validWamControlMessage({ type: "setState", data: smallView }), false,
  "queued state accounts for its retained backing buffer");
assert.equal(validWamControlMessage({ type: "sysex", data: smallView }), false,
  "queued SysEx accounts for its retained backing buffer");
await assert.rejects(wam.setState("16777217"), /payload/, "numeric strings cannot allocate state buffers");
await assert.rejects(wam.setState(new Uint8Array(16 * 1024 * 1024 + 1)), /payload/);
const pending = wam.getState();
wam.destroy();
await assert.rejects(pending, /destroyed/);
assert.equal(wam._pending.size, 0);
assert.equal(lastNode.port.onmessage, null);
assert.equal(lastNode.closed, true);
assert.equal(lastNode.disconnected, true);
await assert.rejects(wam.getState(), /not available/);

descriptor = null;
const slow = PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js" });
const rejectedSlow = assert.rejects(slow, /timed out|descriptor/, "missing metadata cannot produce a usable node");
await Promise.resolve();
const lateNode = lastNode;
const lateHandler = lateNode.port.onmessage;
await new Promise((resolve) => setTimeout(resolve, 1550));
await rejectedSlow;
lateHandler({ data: { type: "descriptor", json: JSON.stringify({ inputChannels: 4, outputChannels: 4 }) } });
assert.equal(lateNode.disconnected, true, "late metadata cannot revive a rejected node");

const concurrent = new PulpWAM(ctx, { processor: "http://localhost/wam-processor.js" });
const firstReady = concurrent.initialize();
firstReady.catch(() => {});
await Promise.resolve();
const firstNode = lastNode;
const secondRejected = assert.rejects(concurrent.initialize(), /already initializing/,
  "a second direct initialize cannot replace descriptor ownership");
await Promise.resolve();
assert.equal(lastNode, firstNode, "concurrent initialize must not construct a second node");
firstNode.port.onmessage({ data: { type: "descriptor", json: JSON.stringify({ inputChannels: 2, outputChannels: 2 }) } });
assert.equal(await firstReady, concurrent);
await secondRejected;
concurrent.destroy();

const direct = new PulpWAM(ctx, { processor: "http://localhost/wam-processor.js" });
const directFailed = assert.rejects(direct.initialize(), /timed out/, "direct initialize refuses missing metadata");
await Promise.resolve();
const directNode = lastNode;
const directHandler = directNode.port.onmessage;
await directFailed;
assert.equal(directNode.closed, true, "direct timeout closes its port");
assert.equal(directNode.disconnected, true, "direct timeout disconnects its node");
directHandler({ data: { type: "descriptor", json: JSON.stringify({ inputChannels: 2, outputChannels: 2 }) } });
assert.equal(direct.descriptor, null, "late metadata cannot populate a timed-out direct instance");
assert.equal(direct.audioNode, null);

descriptor = { type: "descriptor", json: JSON.stringify({ inputChannels: 4, outputChannels: 4 }) };
const wide = await PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js", channelCount: 4 });
assert.equal(lastNode.options.outputChannelCount[0], 4);
assert.equal(lastNode.options.processorOptions.channelCount, 4);
wide.destroy();
await assert.rejects(PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js" }),
  /declared bus exceeds channelCount/, "wider plug-in cannot silently render in stereo");

descriptor = { type: "descriptor", json: JSON.stringify({ hasAudioInput: true, hasAudioOutput: true }) };
const legacy = await PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js" });
assert.equal(legacy.descriptor.hasAudioOutput, true, "legacy descriptor remains usable");
legacy.destroy();
const initial = await PulpWAM.createInstance(ctx, [5, 6], { processor: "http://localhost/wam-processor.js" });
assert.deepEqual(lastNode.messages.at(-1).data, new Uint8Array([5, 6]), "initial state is normalized");
initial.destroy();
descriptor = { type: "descriptor", json: "{}" };
await assert.rejects(PulpWAM.createInstance(ctx, null, { processor: "http://localhost/wam-processor.js" }),
  /declared bus exceeds/, "missing bus metadata is not accepted as a valid descriptor");

assert.equal(validWamControlMessage({ type: "unknown" }), false);
assert.equal(validWamControlMessage({ type: "getState", reqId: 1 }), true);
assert.equal(validWamControlMessage({ type: "param", id: 1, value: NaN }), false);
assert.equal(validWamControlMessage({ type: "setState", data: new Uint8Array(16 * 1024 * 1024 + 1) }), false);
const queue = [];
assert.equal(queueWamControlMessage(queue, { type: "unknown" }), false);
assert.equal(queueWamControlMessage(queue, { type: "setState", data: new Uint8Array(16 * 1024 * 1024) }), true);
assert.equal(queueWamControlMessage(queue, { type: "sysex", data: new Uint8Array([0xf0, 0xf7]) }), false);
assert.equal(queue.length, 1, "pre-ready queue bounds total payload bytes");

const memory = new ArrayBuffer(4096);
let ptr = 4;
const bridge = { exports: { memory: { buffer: memory } },
  malloc(bytes) { const at = ptr; ptr += bytes; return at; },
  f32: () => new Float32Array(memory) };
const ports = makeWamAudioPorts(bridge, 2, 4);
ports.writeInput([new Float32Array([0.25, 0.5])], 2, 2);
assert.equal(bridge.f32()[1], 0.25);
ports.setInputSample(1, 0, 1);
ports.writeInput([new Float32Array([0.25, 0.5])], 2, 2);
assert.equal(bridge.f32()[9], 0, "missing input lane is cleared");
const output = [new Float32Array(2), new Float32Array(2)];
ports.readInto(output, 2, 1);
assert.deepEqual([...output[1]], [0, 0], "inactive output lane is not copied");
const stereo = [new Float32Array([0.25, 0.5]), new Float32Array([-0.5, -0.25])];
ports.writeInput(stereo, 2, 2);
assert.deepEqual([...bridge.f32().slice(1, 3)], [...stereo[0]], "stereo left lane is intact");
assert.deepEqual([...bridge.f32().slice(9, 11)], [...stereo[1]], "stereo right lane is intact");


const originalCreateInstance = PulpWAM.createInstance;
try {
  let passedUrls;
  PulpWAM.createInstance = async (_ctx, _state, urls) => {
    passedUrls = urls;
    return { descriptor: {}, audioNode: {}, getParameterInfo: async () => [], destroy() {} };
  };
  const adapter = await createWamAdapter(ctx, { channelCount: 4 });
  assert.equal(passedUrls.channelCount, 4, "package adapter forwards the selected physical width");
  adapter.destroy();
} finally { PulpWAM.createInstance = originalCreateInstance; }

console.log("WAM core request, queue and bus controls: ok");
