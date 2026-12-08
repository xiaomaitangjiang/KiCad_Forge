import { useCallback, useMemo, useSyncExternalStore } from 'react'
import { appPluginRuntime } from '../plugin-host/app-host.ts'

export function usePluginEntries(slot: string, host = appPluginRuntime.host) {
  const subscribe = useCallback((callback: () => void) => host.subscribe(slot, callback), [host, slot])
  const getSnapshot = useCallback(() => host.entries(slot), [host, slot])
  const entries = useSyncExternalStore(subscribe, getSnapshot, getSnapshot)
  return useMemo(() => host.entriesWithIcons?.(slot, entries) ?? entries, [host, slot, entries])
}
