// Coordinate disposal across page facades without patching caller objects:
// sealed adapters remain usable and retain their receiver during teardown.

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
