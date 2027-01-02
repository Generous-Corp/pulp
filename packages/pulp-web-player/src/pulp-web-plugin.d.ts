/** Public, backend-neutral web plug-in contract (W3).
 *
 * This is the API a page receives from the WAM and WebCLAP adapters.  Keeping
 * this contract separate from the internal HostAdapter lets a page use stable
 * parameter ids and transport values without knowing which browser ABI loaded
 * the plug-in.
 */
export interface PulpWebParameter {
  readonly id: string;
  readonly name: string;
  readonly min: number;
  readonly max: number;
  readonly default: number;
  readonly unit: string;
  /** Parameter increment, forwarded from adapter `steps` or `step` metadata. */
  readonly steps?: number;
}
export interface PulpWebTransport {
  readonly playing: boolean;
  readonly bpm: number;
  readonly ppq: number;
  readonly timeSig: readonly [number, number];
}
export interface PulpWebChannels {
  readonly inputs: number | null;
  readonly outputs: number | null;
}
export interface PulpWebPlugin {
  readonly parameters: ReadonlyArray<PulpWebParameter>;
  /**
   * Set a parameter on the page timeline. `atTime` is an AudioContext-time
   * timestamp in seconds; omitting it requests the adapter's immediate path.
   * Adapters that do not support scheduling reject an explicit timestamp before
   * a port write; omitted `atTime` remains the immediate path. A scheduling
   * adapter receives the value unchanged. The shipped WAM and WebCLAP adapters
   * currently reject this timestamp, so exact backend scheduling is not claimed.
   */
  setParameter(id: string, value: number, atTime?: number): void;
  /** Refuses unsupported adapters before any transport write. */
  setTransport(t: PulpWebTransport): void;
  /** Plug-in latency plus the AudioContext output latency, in seconds. */
  readonly latencySeconds: number;
  readonly channels: PulpWebChannels;
  /** Send MIDI. Shipped adapters refuse explicit AudioContext-time `atTime`. */
  sendMidi(bytes: Uint8Array, atTime?: number): void;
  getState(): Promise<Uint8Array>;
  setState(s: Uint8Array): Promise<void>;
  destroy(): void;
}
