import type {
  HostAdapter,
  ParameterInfo,
} from "./adapters/adapter.js";
import type {
  PulpWebChannels,
  PulpWebParameter,
  PulpWebPlugin,
  PulpWebTransport,
} from "./pulp-web-plugin.js";

export type {
  HostAdapter,
  ParameterInfo,
  PulpWebChannels,
  PulpWebParameter,
  PulpWebPlugin,
  PulpWebTransport,
};

export interface WebPlayerUrls {
  dsp?: string;
  processor?: string;
  /** Physical WAM bus width known by the page; defaults to two. */
  channelCount?: number;
}

export interface PlayerHandle {
  destroy(): void;
  setParam(id: ParameterInfo["id"], value: number): void;
  getParam(id: ParameterInfo["id"]): Promise<number> | undefined;
  noteOn(note: number, velocity?: number): void;
  noteOff(note: number): void;
  sendSysex(bytes: Uint8Array | ArrayLike<number>): void;
  readonly state: Record<string, unknown>;
}

export interface OnReadyContext {
  adapter: HostAdapter;
  ctx: BaseAudioContext;
  params: readonly ParameterInfo[];
  mode: string;
  root: HTMLElement;
}

export interface PlayerOptions {
  root?: HTMLElement;
  title?: string;
  subtitle?: string;
  mode?: string;
  dspUrl?: string;
  processorUrl?: string;
  paramRows?: number;
  midiViz?: string;
  synthUrls?: WebPlayerUrls;
  galleryHref?: string;
  sourceHref?: string;
  hostLabel?: string;
  hostDocsHref?: string;
  tokensHref?: string;
  fontHref?: string;
  theme?: string;
  inputGain?: number;
  stateMemo?: boolean;
  initialParams?: Record<string, number>;
  choices?: Record<string, unknown>;
  widgets?: Record<string, unknown>;
  controllers?: unknown;
  customUi?: unknown;
  fileUpload?: unknown;
  createAdapter?: (ctx: BaseAudioContext, urls: WebPlayerUrls) => Promise<HostAdapter>;
  onReady?: (context: OnReadyContext) =>
    | void
    | { destroy?: () => void | Promise<void> }
    | Promise<void | { destroy?: () => void | Promise<void> }>;
}

export interface ShellOptions extends PlayerOptions {
  createAdapter: (ctx: BaseAudioContext, urls: WebPlayerUrls) => Promise<HostAdapter>;
}

/** Mount the shared player shell and return its lifecycle handle. */
export function mountDemo(options?: PlayerOptions): Promise<PlayerHandle>;

/** Create the stable page facade from any WAM or WebCLAP HostAdapter. */
export function createPulpWebPlugin(
  adapter: HostAdapter,
  context?: BaseAudioContext | { sampleRate?: number; outputLatency?: number; baseLatency?: number },
): Promise<PulpWebPlugin>;

export function createWamAdapter(ctx: BaseAudioContext, urls?: WebPlayerUrls): Promise<HostAdapter>;
export function createWclapAdapter(
  ctx: BaseAudioContext,
  urls: { dsp?: string; processor?: string; wasmUrl?: string; workletUrl?: string },
  options?: Record<string, unknown>,
): Promise<HostAdapter>;

export interface PluginStateParts { params: Uint8Array; plugin: Uint8Array; }
export function crc32(bytes: Uint8Array): number;
export function parseContainer(bytes: Uint8Array): PluginStateParts;
export function buildContainer(params: Uint8Array, plugin: Uint8Array): Uint8Array;
export function setPluginBlob(adapter: HostAdapter, plugin: Uint8Array): Promise<Uint8Array>;
export function getPluginBlob(adapter: HostAdapter): Promise<Uint8Array>;

export function createWidget(kind: string, options: Record<string, unknown>): unknown;
export function kindFor(parameter: ParameterInfo, override?: string): string;
export function formatValue(parameter: ParameterInfo, value: number): string;
export function initModality(root?: HTMLElement): void;

export function mountShell(options: ShellOptions): Promise<PlayerHandle>;
export { mountDemo as default };
