export { createSnapshotStore } from '@kiforge/plugin-sdk'

/** Host-side selector hook adapter; the SDK only exposes its type. */
export function bindUseSnapshot(useSyncExternalStore: typeof import("react").useSyncExternalStore) {
  return function useSnapshot<T>(store: import("@kiforge/plugin-sdk").SnapshotStore<T>) {
    return useSyncExternalStore(store.subscribe, store.getSnapshot, store.getSnapshot)
  }
}
