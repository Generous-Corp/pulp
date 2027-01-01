// Keep adapter teardown single-owner when a page facade and the shell both
// release the same session. Caller objects are never patched: a sealed adapter
// remains usable and the backend still receives its own adapter as `this`.

/**
 * Dispose a HostAdapter at most once, preserving its receiver.
 *
 * @param {object|null|undefined} adapter
 * @returns {*} the first destroy() result, or undefined after disposal
 */
const disposedAdapters = new WeakSet();

export function disposeAdapterOnce(adapter) {
  if (!adapter || typeof adapter.destroy !== "function" || disposedAdapters.has(adapter)) {
    return undefined;
  }
  disposedAdapters.add(adapter);
  return adapter.destroy.call(adapter);
}
