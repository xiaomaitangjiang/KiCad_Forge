import { useRef, useState } from 'react'
import { createMatchingRefresh } from '../models/matching-refresh.ts'
import type { createEditWriteCoordinator } from '../editing/write-coordinator.ts'
import type { useStatus, useLibraries } from './useData.ts'
import type { createSymbolBrowser } from '../models/symbol-browser.ts'

export function useMatchingRefresh(browser: ReturnType<typeof createSymbolBrowser>, counts: ReturnType<typeof useStatus>,
  libraries: ReturnType<typeof useLibraries>, gate: ReturnType<typeof createEditWriteCoordinator>) {
  const live = useRef({ counts, libraries })
  live.current = { counts, libraries }
  const [matching] = useState(() => createMatchingRefresh({
    queryKey: () => JSON.stringify(browser.getSnapshot().query),
    status: () => live.current.counts.status,
    symbols: browser.refresh,
    libraries: () => live.current.libraries.loadLibrariesTracked(),
    readStatus: () => live.current.counts.loadStatusTracked(),
    begin: gate.begin,
    end: gate.end,
  }))
  return matching
}
