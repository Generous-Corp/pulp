import assert from "node:assert/strict";
import { document } from "./dom-shim.mjs";
import { mountShell, createWclapAdapter, buildContainer, parseContainer } from "../src/index.js";

const delay = (ms = 0) => new Promise((resolve) => setTimeout(resolve, ms));
const errors = [];
process.on("unhandledRejection", (error) => errors.push(error));
let accept = true;
let state = buildContainer(new Uint8Array(0), new Uint8Array(0));
const writes = [];
globalThis.fetch = async () => ({ ok: true, arrayBuffer: async () => new ArrayBuffer(8) });
globalThis.AudioWorkletNode = class {
  constructor() {
    this.port = {
      postMessage: (message) => {
        if (message.type === "load") queueMicrotask(() => this.reply({ type: "ready",
          descriptor: { name: "Memo", hasAudioInput: true, hasAudioOutput: true, hasState: true },
          params: [{ id: 1, name: "Gain", min: 0, max: 1, default: 0.5 }] }));
        if (message.type === "getState") queueMicrotask(() => this.reply({ type: "stateResult",
          token: message.token, bytes: Array.from(state) }));
        if (message.type === "setState") {
          writes.push(message.bytes);
          if (accept) state = message.bytes.slice();
          queueMicrotask(() => this.reply({ type: "setStateResult", token: message.token, ok: accept, error: null }));
        }
      }, close() {},
    };
  }
  reply(data) { this.port.onmessage?.({ data }); }
  connect() {}
  disconnect() {}
};
const root = document.createElement("div");
document.body.appendChild(root);
const player = await mountShell({ root, mode: "audio-effect", stateMemo: true, paramRows: 1,
  dspUrl: "memory:plugin", processorUrl: "memory:worklet", createAdapter: createWclapAdapter });
await globalThis.__start();
const memo = root.querySelector("#memo");
const stat = root.querySelector("#memostat");
const click = (id) => root.querySelector(id).dispatchEvent({ type: "click" });
memo.value = "accepted";
click("#memosave"); await delay();
assert.match(stat.textContent, /^saved \(/, "accepted restore is saved");
assert.ok(parseContainer(state).plugin.length > 0, "accepted memo reached the worklet");
const acceptedState = state.slice();
accept = false;
memo.value = "refused";
click("#memosave"); await delay();
assert.match(stat.textContent, /save failed/i, "refused save cannot report success");
assert.deepEqual(state, acceptedState, "refused save leaves worklet state intact");
memo.value = "visible";
click("#memoload"); await delay(40);
assert.match(stat.textContent, /load failed/i, "refused load cannot report restored");
assert.equal(memo.value, "visible", "refused load preserves the visible memo");
memo.value = "debounced";
memo.dispatchEvent({ type: "input" }); await delay(160);
assert.match(stat.textContent, /memo update failed/i, "debounced refusal is reported");
assert.deepEqual(state, acceptedState);
accept = true;
click("#memoload"); await delay(40);
assert.equal(memo.value, "accepted", "accepted load restores saved memo");
assert.match(stat.textContent, /loaded/i);
assert.equal(errors.length, 0, "restore refusal never escapes as an unhandled rejection");
assert.ok(writes.length >= 4, "save, load and debounce exercised the real adapter");
await player.destroy();
console.log("W3 WebCLAP shell state controls: ok");
