// PulpWAM — the main-thread WebAudioModule half of a Pulp WAMv2 plugin.
//
// Conforms to the @webaudiomodules/api WebAudioModule interface. The DSP runs in
// an AudioWorkletProcessor (wam-processor.js) fed by a SINGLE_FILE Emscripten
// module; this class wires the worklet up, relays the descriptor the worklet
// reports, and exposes parameter/state/event control over the worklet port.
//
// Loading model (see wam-processor.js for why): the DSP module BASE64-embeds its
// wasm and is added to the worklet BEFORE the processor module, so the processor
// can read globalThis.Module synchronously. No fetch happens in worklet scope.

import { processorNameForUrl } from "./wam-runtime.mjs";

let instanceCounter = 0;
const MAX_STATE_BYTES = 16 * 1024 * 1024;
const MAX_PENDING_REQUESTS = 32;
const REQUEST_TIMEOUT_MS = 5000;

// Resolve exactly the way audioWorklet.addModule() does, so the URL we hash
// matches the `import.meta.url` the worklet module sees. A bare "./x.js" would
// otherwise hash differently on the two sides.
function absoluteUrl(url) {
  const base = typeof document !== "undefined" ? document.baseURI : self.location.href;
  return new URL(url, base).href;
}

export default class PulpWAM {
  static get isWebAudioModuleConstructor() { return true; }

  // urls: { dsp, processor } — URLs of the SINGLE_FILE DSP module and the
  // processor module. Defaults assume both sit next to this file.
  static async createInstance(audioContext, initialState, urls) {
    const wam = new PulpWAM(audioContext, urls);
    try { await wam.initialize(initialState); return wam; }
    catch (error) { wam.destroy(); throw error; }
  }

  constructor(audioContext, urls = {}) {
    this._audioContext = audioContext;
    this._audioNode = null;
    this._initialized = false;
    this._instanceId = `pulp-wam-${++instanceCounter}`;
    this._descriptor = null;
    this._dspUrl = urls.dsp || new URL("./PulpGainWorklet.js", import.meta.url).href;
    this._processorUrl = absoluteUrl(
      urls.processor || new URL("./wam-processor.js", import.meta.url).href);
    // Web Audio fixes the physical bus width when the node is constructed.
    // Preserve the legacy stereo route unless the caller knows a wider width.
    this._channelCount = urls.channelCount ?? 2;
    if (!Number.isInteger(this._channelCount) || this._channelCount < 1 || this._channelCount > 32) {
      throw new RangeError("WAM channelCount must be between 1 and 32");
    }
    this._pending = new Map(); // id -> {kind, resolve, reject, timer}
    this._reqId = 0;
    this._destroyed = false;
    this._initializing = false;
  }

  get isWebAudioModule() { return true; }
  get audioContext() { return this._audioContext; }
  get audioNode() { return this._audioNode; }
  get initialized() { return this._initialized; }
  get moduleId() { return "com.pulp.wam"; }
  get instanceId() { return this._instanceId; }
  get descriptor() { return this._descriptor; }
  get name() { return this._descriptor?.name || "Pulp Plugin"; }
  get vendor() { return this._descriptor?.vendor || "Pulp"; }

  async initialize(state) {
    if (this._destroyed) throw new Error("PulpWAM was destroyed");
    if (this._initializing || this._initialized) throw new Error("PulpWAM is already initializing or initialized");
    this._initializing = true;
    try {
      return await this._initialize(state);
    } catch (error) {
      this.destroy();
      throw error;
    } finally {
      this._initializing = false;
    }
  }

  async _initialize(state) {
    // One addModule: the processor module imports the SINGLE_FILE DSP factory
    // (served alongside as ./wam-dsp.js) and awaits it at top level, so the
    // Module is ready before the AudioWorkletProcessor constructs.
    await this._audioContext.audioWorklet.addModule(this._processorUrl);
    if (this._destroyed) throw new Error("PulpWAM was destroyed during initialization");

    // The worklet registered itself under a name derived from its module URL, so
    // a second, different plugin in this same AudioContext gets a different name
    // instead of silently binding to this one's DSP.
    const processorName = processorNameForUrl(this._processorUrl);
    const node = new AudioWorkletNode(this._audioContext, processorName, {
      numberOfInputs: 1,
      numberOfOutputs: 1,
      outputChannelCount: [this._channelCount],
      ...(this._channelCount > 2 ? { channelCount: this._channelCount } : {}),
      processorOptions: { channelCount: this._channelCount },
    });

    // The worklet reports its descriptor (and answers state/param requests).
    // A caller must never receive a node before its declared buses are checked.
    const descriptorReady = new Promise((resolve, reject) => {
      this._resolveDescriptor = resolve;
      this._rejectDescriptor = reject;
    });
    node.port.onmessage = (e) => this._onMessage(e.data);
    this._audioNode = node;

    let readyTimer;
    try {
      await Promise.race([descriptorReady, new Promise((_, reject) => {
        readyTimer = setTimeout(() => reject(new Error("PulpWAM descriptor timed out")), 1500);
      })]);
    } finally {
      clearTimeout(readyTimer);
      this._resolveDescriptor = null;
      this._rejectDescriptor = null;
    }
    if (this._destroyed) throw new Error("PulpWAM was destroyed during initialization");
    if (this._lastError) throw new Error(this._lastError);
    this._initialized = true;
    if (state) await this.setState(state);
    return this;
  }

  _onMessage(msg) {
    if (this._destroyed || !msg || typeof msg !== "object") return;
    switch (msg?.type) {
      // MIDI the plugin produced. Subscribe with `wam.onMidiOut = (events) => …`
      // where each event is { offset, bytes }: route it to a WebMIDI output, a
      // visualiser, or another plugin's scheduleMidi().
      case "midiOut":
        this.onMidiOut?.(msg.events, { truncated: !!msg.truncated });
        break;
      case "descriptor":
        try { this._descriptor = JSON.parse(msg.json); } catch { this._descriptor = {}; }
        const inputChannels = this._descriptor?.inputChannels ?? (typeof this._descriptor?.hasAudioInput === "boolean" ? (this._descriptor.hasAudioInput ? 2 : 0) : undefined);
        const outputChannels = this._descriptor?.outputChannels ?? (typeof this._descriptor?.hasAudioOutput === "boolean" ? (this._descriptor.hasAudioOutput ? 2 : 0) : undefined);
        if (!this._descriptor || !Number.isInteger(inputChannels) || !Number.isInteger(outputChannels) ||
            inputChannels < 0 || outputChannels < 0 ||
            outputChannels > this._channelCount || inputChannels > this._channelCount) {
          this._lastError = "WAM declared bus exceeds channelCount; provide the declared width";
          this._rejectDescriptor?.(new Error(this._lastError));
          this.destroy();
          break;
        }
        this._resolveDescriptor?.(this._descriptor);
        break;
      case "parameters":
        try { this._parameters = JSON.parse(msg.json); } catch { this._parameters = []; }
        break;
      // The plugin changed its own parameters (e.g. loading a factory preset
      // when its Program changes). `values` is in the same order as
      // getParameterInfo(). Subscribe with `wam.onParamsChanged = (values) => …`
      // to keep generated controls in step; without this a web UI goes stale,
      // because the ABI is otherwise pull-only.
      case "paramValues":
        this._paramValues = msg.values;
        this.onParamsChanged?.(msg.values, this._parameters || []);
        break;
      case "error":
        // Surface a worklet-side failure rather than silently timing out.
        console.error("PulpWAM worklet error:", msg.error);
        this._lastError = msg.error;
        this._rejectDescriptor?.(new Error(String(msg.error || "PulpWAM worklet error")));
        for (const request of this._pending.values()) {
          clearTimeout(request.timer);
          request.reject(new Error(String(msg.error || "PulpWAM worklet error")));
        }
        this._pending.clear();
        break;
      case "state":
      case "paramValue": {
        const request = this._pending.get(msg.reqId);
        if (!request || request.kind !== msg.type) break;
        let value;
        if (msg.type === "state") {
          if (!(msg.data instanceof Uint8Array) || msg.data.byteLength > MAX_STATE_BYTES) break;
          value = msg.data;
        } else {
          if (typeof msg.value !== "number" || !Number.isFinite(msg.value)) break;
          value = msg.value;
        }
        clearTimeout(request.timer);
        this._pending.delete(msg.reqId);
        request.resolve(value);
        break;
      }
    }
  }

  // Request/response over the port. reqId correlates the reply; any other fields
  // (e.g. paramId) are payload and must not collide with reqId.
  _request(type, extra) {
    if (this._destroyed || !this._audioNode) return Promise.reject(new Error("PulpWAM is not available"));
    if (this._pending.size >= MAX_PENDING_REQUESTS) return Promise.reject(new Error("PulpWAM request limit reached"));
    const reqId = ++this._reqId;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this._pending.delete(reqId);
        reject(new Error(`PulpWAM ${type} timed out`));
      }, REQUEST_TIMEOUT_MS);
      this._pending.set(reqId, { kind: type === "getState" ? "state" : "paramValue", resolve, reject, timer });
      try { this._audioNode.port.postMessage({ type, reqId, ...extra }); }
      catch (error) { clearTimeout(timer); this._pending.delete(reqId); reject(error); }
    });
  }

  setParameterValue(id, value) {
    this._audioNode?.port.postMessage({ type: "param", id, value });
  }
  async getParameterValue(id) { return this._request("getParam", { paramId: id }); }

  /** Send a full SysEx payload (F0 .. F7). `bytes` is a Uint8Array. */
  sendSysex(bytes, offset = 0) {
    this._audioNode?.port.postMessage({ type: "sysex", data: bytes, offset });
  }

  scheduleMidi(status, data1, data2, offset = 0) {
    this._audioNode?.port.postMessage({ type: "midi", status, data1, data2, offset });
  }

  async getState() { return this._request("getState", {}); }
  async setState(data) {
    if (this._destroyed || !this._audioNode) throw new Error("PulpWAM is not available");
    if (!data || typeof data !== "object") throw new RangeError("invalid PulpWAM state payload");
    const length = data instanceof ArrayBuffer ? data.byteLength : data.length;
    if (!Number.isSafeInteger(length) || length < 0 || length > MAX_STATE_BYTES)
      throw new RangeError("invalid PulpWAM state payload");
    let bytes;
    if (data instanceof ArrayBuffer) bytes = new Uint8Array(data);
    else if (data instanceof Uint8Array && data.byteLength === data.buffer.byteLength) bytes = data;
    else {
      bytes = new Uint8Array(length);
      bytes.set(data);
    }
    if (bytes.byteLength > MAX_STATE_BYTES) throw new RangeError("invalid PulpWAM state payload");
    this._audioNode.port.postMessage({ type: "setState", data: bytes });
  }

  /** One-shot DSP-state reset: the plugin clears synced phase / delay history /
   *  held-note maps on the next processed block. Fire-and-forget over the port. */
  reset() { this._audioNode?.port.postMessage({ type: "reset" }); }

  /** Re-prepare the DSP for a new sample rate / block size (e.g. an
   *  AudioContext that turned out to run at 44.1 kHz). Serviced on the audio
   *  thread between render quanta. */
  prepare(sampleRate, blockSize = 128) {
    this._audioNode?.port.postMessage({ type: "prepare", sampleRate, blockSize });
  }

  /** Processor-reported delay-compensation latency, in samples. Reported in the
   *  descriptor the worklet posts on ready; 0 until the descriptor arrives. */
  get latencySamples() { return this._descriptor?.latencySamples || 0; }

  /** Processor-reported tail length, in samples (0 = none, -1 = infinite). */
  get tailSamples() { return this._descriptor?.tailSamples || 0; }

  /** Supply host transport state (Web Audio has none of its own). Fields are
   *  copied into the plugin's ProcessContext each block. */
  setTransport({ isPlaying = false, bpm = 120, positionBeats = 0,
                 positionSamples = 0, timeSigNumerator = 4,
                 timeSigDenominator = 4 } = {}) {
    this._audioNode?.port.postMessage({
      type: "transport", isPlaying, bpm, positionBeats, positionSamples,
      timeSigNumerator, timeSigDenominator,
    });
  }

  // Parameter metadata reported by the worklet (id/label/type/unit/range).
  get parameters() { return this._parameters || []; }
  async getParameterInfo() { return this._parameters || []; }

  async createGui() {
    // Generated controls: one row per parameter, bound to the live param
    // bridge. This is the baseline web editor a Pulp plugin gets when it has no
    // authored web UI — equivalent to a host's auto-generated parameter view.
    const el = document.createElement("div");
    el.style.cssText = "padding:16px;background:#1e1e2e;color:#cdd6f4;font-family:system-ui;border-radius:8px;min-width:300px";
    el.innerHTML = `<h3 style="margin:0 0 2px">${this.name}</h3>` +
      `<p style="margin:0 0 12px;opacity:.6;font-size:12px">WAMv2 · ${this.vendor}</p>`;

    for (const p of this.parameters) {
      const row = document.createElement("div");
      row.style.cssText = "display:flex;align-items:center;gap:10px;margin:10px 0";
      const label = document.createElement("label");
      label.textContent = p.label;
      label.style.cssText = "flex:0 0 92px;font-size:13px";
      const readout = document.createElement("span");
      readout.style.cssText = "flex:0 0 70px;text-align:right;font-variant-numeric:tabular-nums;font-size:12px;opacity:.85";

      let input;
      if (p.type === "boolean") {
        input = document.createElement("input");
        input.type = "checkbox";
        input.checked = p.defaultValue >= 0.5;
        const sync = () => { this.setParameterValue(p.id, input.checked ? 1 : 0); readout.textContent = input.checked ? "on" : "off"; };
        input.addEventListener("change", sync); sync();
      } else if (p.type === "choice" && p.labels?.length) {
        // A stepped parameter that named its values: show the names, not 0..3.
        input = document.createElement("select");
        input.style.cssText = "flex:1";
        p.labels.forEach((name, i) => {
          const opt = document.createElement("option");
          opt.value = String(p.minValue + i * (p.step || 1));
          opt.textContent = name;
          input.appendChild(opt);
        });
        input.value = String(p.defaultValue);
        const sync = () => {
          this.setParameterValue(p.id, parseFloat(input.value));
          readout.textContent = "";
        };
        input.addEventListener("change", sync); sync();
      } else {
        input = document.createElement("input");
        input.type = "range";
        input.min = p.minValue; input.max = p.maxValue;
        // Use the parameter's real step (e.g. 0.1) so the default lands exactly
        // on a step boundary; fall back to a fine step for stepless params.
        input.step = p.step > 0 ? p.step : (p.maxValue - p.minValue) / 1000;
        input.value = p.defaultValue;
        input.style.flex = "1";
        const sync = () => { const v = parseFloat(input.value); this.setParameterValue(p.id, v); readout.textContent = v.toFixed(2) + (p.unit ? " " + p.unit : ""); };
        input.addEventListener("input", sync); sync();
      }
      row.append(label, input, readout);
      el.appendChild(row);
    }
    return el;
  }
  destroyGui(el) { el?.parentNode?.removeChild(el); }

  destroy() {
    if (this._destroyed) return;
    this._destroyed = true;
    for (const request of this._pending.values()) {
      clearTimeout(request.timer);
      request.reject(new Error("PulpWAM was destroyed"));
    }
    this._pending.clear();
    this._rejectDescriptor?.(new Error("PulpWAM was destroyed"));
    const node = this._audioNode;
    if (node) {
      node.port.onmessage = null;
      try { node.port.postMessage({ type: "destroy" }); } catch {}
      try { node.port.close?.(); } catch {}
      try { node.disconnect(); } catch {}
    }
    this._audioNode = null;
  }
}
