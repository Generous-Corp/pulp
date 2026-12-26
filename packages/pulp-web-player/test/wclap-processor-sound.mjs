// The shipped WebCLAP worklet, driven in Node: does the plugin make sound?
//
//   node wclap-processor-sound.mjs <instrument.wasm> <effect.wasm>
//
// An instrument is played a note; an effect is fed a sine. Each is then run a
// second time with the process call forced to one stereo port in and one out,
// which the host once did for every plugin: the instrument must go silent, so
// this test is known to see that fault. It needs built WebCLAP modules, so it is
// not part of `npm test`; the WebCLAP deploy workflow runs it.
import { readFileSync } from "node:fs";

const [instrumentPath, effectPath] = process.argv.slice(2);
if (!instrumentPath || !effectPath) {
  console.error("usage: node wclap-processor-sound.mjs <instrument.wasm> <effect.wasm>");
  process.exit(2);
}

let Processor; let sent = [];
globalThis.sampleRate = 48000;
globalThis.currentTime = 0;
globalThis.AudioWorkletProcessor = class {
  constructor() { this.port = { postMessage: (m) => sent.push(m) }; }
};
globalThis.registerProcessor = (_name, cls) => { Processor = cls; };
await import("../src/vendor/pulp-wasm/wclap-processor.js");

function peak(path, { note, fixedPorts = false }) {
  sent = [];
  const node = new Processor({ processorOptions: {} });
  node._onMessage({ type: "load", bytes: readFileSync(path) });
  if (!sent.some((m) => m.type === "ready")) throw new Error(`${path} did not load: ${JSON.stringify(sent)}`);
  if (fixedPorts) {
    const { host, _proc } = node.plugin;
    host.setU32(_proc + 24, 1); // clap_process_t.audio_inputs_count
    host.setU32(_proc + 28, 1); // clap_process_t.audio_outputs_count
  }
  if (note) node._onMessage({ type: "midi", bytes: [0x90, 60, 110] });
  let max = 0;
  for (let block = 0; block < 200; block++) {
    const tone = Float32Array.from({ length: 128 }, (_, i) => 0.25 * Math.sin((block * 128 + i) * 0.0576));
    const out = [new Float32Array(128), new Float32Array(128)];
    node.process([note ? [] : [tone, tone]], [out]);
    for (const channel of out) for (const v of channel) max = Math.max(max, Math.abs(v));
  }
  return max;
}

let failed = 0;
const check = (ok, message) => { console.log(`${ok ? "  ok  " : "FAIL  "}${message}`); if (!ok) failed++; };

const instrument = peak(instrumentPath, { note: true });
check(instrument > 0.01, `instrument makes sound (peak ${instrument.toFixed(3)})`);
const effect = peak(effectPath, { note: false });
check(effect > 0.01, `effect makes sound (peak ${effect.toFixed(3)})`);
const control = peak(instrumentPath, { note: true, fixedPorts: true });
check(control === 0, `control: with fixed 1-in/1-out counts the instrument is silent (peak ${control.toFixed(3)})`);
process.exit(failed ? 1 : 0);
