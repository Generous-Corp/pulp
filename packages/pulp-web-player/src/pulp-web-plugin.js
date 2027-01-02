// Public W3 facade. It translates the internal HostAdapter's numeric metadata
// and WAM transport vocabulary into the stable, backend-neutral page API.

import { disposeAdapterOnce } from "./disposable-adapter.js";
import { midiMessage } from "./adapters/midi-message.js";

function mapParameter(p) {
  return {
    id: String(p.id),
    name: p.name ?? p.label ?? String(p.id),
    min: Number(p.min ?? p.minValue ?? 0),
    max: Number(p.max ?? p.maxValue ?? 1),
    default: Number(p.default ?? p.defaultValue ?? 0),
    unit: p.unit ?? "",
    ...(p.steps != null ? { steps: Number(p.steps) }
      : p.step > 0 ? { steps: Number(p.step) } : {}),
  };
}

function rejectUnsupportedTimestamp(adapter, atTime) {
  const hasTimedSetter = typeof adapter.setParameter === "function";
  if (atTime !== undefined &&
      (!hasTimedSetter || adapter.supportsParameterScheduling === false)) {
    throw new RangeError("parameter atTime is not supported by this adapter");
  }
}

function rejectUnsupportedTransport(adapter) {
  if (typeof adapter.setTransport !== "function" || adapter.supportsTransport === false) {
    throw new RangeError("transport is not supported by this adapter");
  }
}

/**
 * @param {import("./adapters/adapter.d.ts").HostAdapter} adapter
 * @param {BaseAudioContext} context
 * @returns {Promise<import("./pulp-web-plugin.d.ts").PulpWebPlugin>}
 */
export async function createPulpWebPlugin(adapter, context = {}) {
  const raw = await adapter.getParameterInfo();
  let info = raw.map(mapParameter);
  let byId = new Map(raw.map((p) => [String(p.id), p.id]));
  const refreshCatalog = () => {
    const live = adapter.parameters;
    if (!Array.isArray(live)) return;
    info = live.map(mapParameter);
    byId = new Map(live.map((p) => [String(p.id), p.id]));
  };
  let dead = false;
  const ensureLive = () => { if (dead) throw new Error("PulpWebPlugin has been destroyed"); };
  return {
    get parameters() { refreshCatalog(); return info.slice(); },
    setParameter(id, value, atTime) {
      ensureLive();
      refreshCatalog();
      const adapterId = byId.get(String(id));
      if (adapterId === undefined) throw new RangeError(`unknown parameter: ${id}`);
      rejectUnsupportedTimestamp(adapter, atTime);
      if (typeof adapter.setParameter === "function") adapter.setParameter(adapterId, value, atTime);
      else adapter.setParameterValue(adapterId, value);
    },
    setTransport(t) {
      ensureLive();
      rejectUnsupportedTransport(adapter);
      adapter.setTransport(t);
    },
    get latencySeconds() { return Number(adapter.latencySeconds) || 0; },
    get channels() { return adapter.channels || { inputs: null, outputs: null }; },
    sendMidi(bytes, atTime) {
      ensureLive();
      if (atTime !== undefined && (adapter.supportsMidiScheduling !== true ||
          typeof adapter.sendMidi !== "function")) throw new RangeError("MIDI atTime is not supported by this adapter");
      if (typeof adapter.sendMidi === "function") return adapter.sendMidi(bytes, atTime);
      const { data, sysex } = midiMessage(bytes);
      if (sysex) return adapter.sendSysex(data, 0);
      return adapter.scheduleMidi(data[0], data[1], data[2] ?? 0, 0);
    },
    async getState() { ensureLive(); return adapter.getState(); },
    async setState(bytes) { ensureLive(); await adapter.setState(bytes); },
    destroy() { if (!dead) { dead = true; disposeAdapterOnce(adapter); } },
  };
}

export default createPulpWebPlugin;
