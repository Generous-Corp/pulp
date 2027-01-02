import assert from "node:assert/strict";
import { document } from "./dom-shim.mjs";
import { mountShell, createWclapAdapter, buildContainer, parseContainer } from "../src/index.js";

const delay = (ms = 0) => new Promise((resolve) => setTimeout(resolve, ms));
const errors = [];
process.on("unhandledRejection", (error) => errors.push(error));
let accept = true;
const emptyState = () => buildContainer(new Uint8Array(0), new Uint8Array(0));
const nodes = [];
let deferRestore = false, heldRestore, deferRead = false, heldRead;
const state = () => nodes.at(-1).state;
const writes = [];
globalThis.fetch = async () => ({ ok: true, arrayBuffer: async () => new ArrayBuffer(8) });
globalThis.AudioWorkletNode = class {
  constructor() {
    this.state = emptyState();
    nodes.push(this);
    this.port = {
      postMessage: (message) => {
        if (message.type === "load") queueMicrotask(() => this.reply({ type: "ready",
          descriptor: { name: "Memo", hasAudioInput: true, hasAudioOutput: true, hasState: true },
          params: [{ id: 1, name: "Gain", min: 0, max: 1, default: 0.5 }] }));
        if (message.type === "getState") {
          if (deferRead) { deferRead = false; heldRead = { node: this, message }; return; }
          queueMicrotask(() => this.reply({ type: "stateResult", token: message.token, bytes: Array.from(this.state) }));
        }
        if (message.type === "setState") {
          writes.push(message.bytes);
          if (deferRestore) { deferRestore = false; heldRestore = { node: this, message }; return; }
          if (accept) this.state = message.bytes.slice();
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
assert.ok(parseContainer(state()).plugin.length > 0, "accepted memo reached the worklet");
const acceptedState = state().slice();
accept = false;
memo.value = "refused";
click("#memosave"); await delay();
assert.match(stat.textContent, /save failed/i, "refused save cannot report success");
assert.deepEqual(state(), acceptedState, "refused save leaves worklet state intact");
memo.value = "visible";
click("#memoload"); await delay(40);
assert.match(stat.textContent, /load failed/i, "refused load cannot report restored");
assert.equal(memo.value, "visible", "refused load preserves the visible memo");
memo.value = "debounced";
memo.dispatchEvent({ type: "input" }); await delay(160);
assert.match(stat.textContent, /memo update failed/i, "debounced refusal is reported");
assert.deepEqual(state(), acceptedState);
accept = true;
click("#memoload"); await delay(40);
assert.equal(memo.value, "accepted", "accepted load restores saved memo");
assert.match(stat.textContent, /loaded/i);
for (const trigger of [() => { click("#memosave"); }, () => globalThis.__memo.save()]) {
  deferRestore = true;
  memo.value = "stale session";
  const oldSave = trigger();
  await delay();
  assert.equal(heldRestore.node, nodes.at(-1), "restore acknowledgment is pending on the old adapter");
  root.querySelector("#stop").dispatchEvent({ type: "click" }); await delay();
  await globalThis.__start();
  memo.value = "fresh session";
  click("#memosave"); await delay();
  click("#memoload"); await delay(40);
  await globalThis.__memo.set("unsaved replacement");
  const goodStatus = stat.textContent, goodState = state().slice();
  heldRestore.node.state = heldRestore.message.bytes.slice();
  heldRestore.node.reply({ type: "setStateResult", token: heldRestore.message.token, ok: true });
  if (oldSave) await assert.rejects(oldSave, /session|superseded/);
  await delay();
  assert.equal(stat.textContent, goodStatus, "stale save cannot change the new status");
  assert.deepEqual(state(), goodState, "stale save cannot snapshot the new adapter");
  memo.value = "changed";
  click("#memoload"); await delay(40);
  assert.equal(memo.value, "fresh session", "stale save cannot replace the good snapshot");
}
deferRead = true;
memo.value = "stale read";
const writesBeforeRead = writes.length;
click("#memosave"); await delay();
root.querySelector("#stop").dispatchEvent({ type: "click" }); await delay();
await globalThis.__start();
const replacementState = state().slice();
heldRead.node.reply({ type: "stateResult", token: heldRead.message.token, bytes: Array.from(heldRead.node.state) });
await delay();
assert.equal(writes.length, writesBeforeRead, "old state read cannot write to the replacement adapter");
assert.deepEqual(state(), replacementState);
assert.equal(errors.length, 0, "restore refusal never escapes as an unhandled rejection");
assert.ok(writes.length >= 4, "save, load and debounce exercised the real adapter");
await player.destroy();
console.log("W3 WebCLAP shell state controls: ok");
