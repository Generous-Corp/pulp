// adapters/wam.js — the default host adapter for @danielraffel/web-player.
//
// Wraps a Pulp WAMv2 instance (the vendored main-thread host, wam-plugin.js)
// behind the host-adapter interface the shell drives (see adapter.d.ts). This is
// the ONE module in the package that imports a plugin backend; the shell never
// does. A future WebCLAP adapter (adapters/wclap.js) would live beside this and
// expose the same shape over wclap-host.mjs instead.
//
// Factory:  createWamAdapter(ctx, { dsp, processor }) → Promise<HostAdapter>

import PulpWAM from "../vendor/pulp-wasm/wam-plugin.js";
import { midiMessage } from "./midi-message.js";

/**
 * @param {BaseAudioContext} ctx
 * @param {{ dsp?: string, processor?: string, channelCount?: number }} urls  SINGLE_FILE DSP + processor module URLs
 * @returns {Promise<import("./adapter.js").HostAdapter>}
 */
export function createWamAdapter(ctx, urls = {}) {
  return PulpWAM
    .createInstance(ctx, null, { dsp: urls.dsp, processor: urls.processor, channelCount: urls.channelCount })
    .then((wam) => wrapWamInstance(ctx, wam));
}

function wrapWamInstance(ctx, wam) {
  return {
    get descriptor() { return wam.descriptor; },
    get audioNode() { return wam.audioNode; },
    getParameterInfo: () => wam.getParameterInfo(),
    setParameterValue: (id, value) => wam.setParameterValue(id, value),
    supportsParameterScheduling: false,
    getParameterValue: (id) => wam.getParameterValue(id),
    get parameters() { return wam.parameters || []; },
    // WAMv2's parameter port has no host timestamp field. The public facade
    // preserves atTime for adapters that can schedule it; this backend remains
    // immediate/block-quantized until a timestamp-capable WAM seam exists.
    setParameter: (id, value, atTime) => {
      if (atTime !== undefined) throw new RangeError("parameter atTime is not supported by this adapter");
      wam.setParameterValue(id, value);
    },
    supportsTransport: typeof wam.setTransport === "function",
    setTransport: (t = {}) => {
      if (typeof wam.setTransport !== "function") {
        throw new RangeError("transport is not supported by this WAM instance");
      }
      wam.setTransport({
        isPlaying: !!t.playing,
        bpm: Number.isFinite(t.bpm) && t.bpm > 0 ? t.bpm : 120,
        positionBeats: Number.isFinite(t.ppq) ? t.ppq : 0,
        positionSamples: Math.round((Number.isFinite(t.ppq) ? t.ppq : 0) * 60 /
          (Number.isFinite(t.bpm) && t.bpm > 0 ? t.bpm : 120) * (Number(ctx.sampleRate) || 48000)),
        timeSigNumerator: t.timeSig?.[0] || 4,
        timeSigDenominator: t.timeSig?.[1] || 4,
      });
    },
    get latencySeconds() {
      const rate = Number(ctx.sampleRate) || 48000;
      const output = Number(ctx.outputLatency ?? ctx.baseLatency) || 0;
      return (Number(wam.latencySamples) || 0) / rate + output;
    },
    get channels() {
      const d = wam.descriptor || {};
      return {
        inputs: Number.isInteger(d.inputChannels) && d.inputChannels >= 0 ? d.inputChannels : (d.hasAudioInput === false ? 0 : null),
        outputs: Number.isInteger(d.outputChannels) && d.outputChannels >= 0 ? d.outputChannels : (d.hasAudioOutput === false ? 0 : null),
      };
    },
    supportsMidiScheduling: false,
    sendMidi: (bytes, atTime) => {
      if (atTime !== undefined) throw new RangeError("MIDI atTime is not supported by this adapter");
      const { data, sysex } = midiMessage(bytes);
      if (sysex) return wam.sendSysex(data, 0);
      return wam.scheduleMidi(data[0], data[1], data[2] ?? 0, 0);
    },
    scheduleMidi: (status, d1, d2, offset = 0) => wam.scheduleMidi(status, d1, d2, offset),
    sendSysex: (bytes, offset = 0) => wam.sendSysex(bytes, offset),
    getState: () => wam.getState(),
    setState: (bytes) => wam.setState(bytes),
    // onMidiOut / onParamsChanged are handler PROPERTIES the instance reads back
    // (`this.onMidiOut?.(…)`), so forward assignment straight through.
    get onMidiOut() { return wam.onMidiOut; },
    set onMidiOut(fn) { wam.onMidiOut = fn; },
    get onParamsChanged() { return wam.onParamsChanged; },
    set onParamsChanged(fn) { wam.onParamsChanged = fn; },
    // Another instance on the SAME AudioContext (the chained-synth voice pool).
    createSecondary: (secondaryUrls) => createWamAdapter(ctx, secondaryUrls),
    destroy: () => wam.destroy(),
  };
}

export default createWamAdapter;
