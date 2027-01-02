import mountDemo, {
  buildContainer,
  crc32,
  createPulpWebPlugin,
  createWamAdapter,
  createWclapAdapter,
  createWidget,
  formatValue,
  getPluginBlob,
  initModality,
  kindFor,
  mountShell,
  parseContainer,
  setPluginBlob,
  type HostAdapter,
  type ParameterInfo,
  type PulpWebPlugin,
  type PulpWebTransport,
} from "@danielraffel/web-player";

declare const adapter: HostAdapter;

// Compile every value in the declared package root. A separate Node probe
// imports these names at runtime so a declaration cannot invent an export.
export const runtimeExports = [mountDemo, mountShell, createPulpWebPlugin,
  createWamAdapter, createWclapAdapter,
  parseContainer, buildContainer, crc32, setPluginBlob, getPluginBlob,
  createWidget, kindFor, formatValue, initModality];

const transport: PulpWebTransport = {
  playing: true,
  bpm: 120,
  ppq: 0,
  timeSig: [4, 4],
};

export async function usePagePlugin(plugin: PulpWebPlugin): Promise<number> {
  // `atTime` is AudioContext time in seconds and remains observable at the
  // facade seam; backend scheduling parity is a separate qualification gate.
  plugin.setParameter("gain", 0.5, 12.5);
  plugin.setTransport(transport);
  plugin.sendMidi(new Uint8Array([0x90, 60, 100]), 12.5);
  return plugin.latencySeconds;
}

export async function mountPage(): Promise<void> {
  const plugin = await createPulpWebPlugin(adapter);
  await usePagePlugin(plugin);
  plugin.destroy();
  const descriptor = { id: undefined as ParameterInfo["id"] | undefined };
  const handle = await mountDemo({
    dspUrl: "./wam-dsp.js", processorUrl: "./wam-processor.js",
    channelCount: 4,
    onReady: ({ params, slot }) => { descriptor.id = params[0]?.id; slot.dataset.ready = "true"; },
  });
  const id = descriptor.id;
  if (id === undefined) throw new Error("plugin has no parameters");
  handle.setParam(id, 0.5);
  const read: Promise<number> | undefined = handle.getParam(id);
  if (read) await read;
  handle.destroy();
  await mountShell({ createAdapter: async () => adapter });
  // @ts-expect-error the shell requires options and an adapter factory
  await mountShell();
  // @ts-expect-error the default mount does not accept adapter URL field names
  await mountDemo({ dsp: "./wam-dsp.js" });
  // @ts-expect-error the default mount does not accept processor URL field names
  await mountDemo({ processor: "./wam-processor.js" });
  // @ts-expect-error asynchronous onReady handles are not supported by the shell
  await mountDemo({ onReady: async () => ({ destroy() {} }) });
  // @ts-expect-error initModality uses the document and accepts no root
  initModality(document.body);
  // @ts-expect-error this shell creates its own AudioContext
  await mountDemo({ audioContext: new AudioContext() });
}
