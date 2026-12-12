import { api } from '../api.ts'
import { WORKBENCH_LAYOUT_KEY, serializeWorkbenchLayout, type WorkbenchLayout } from '../workbench/layout.ts'
import type { WorkbenchStoreState } from './controller.ts'

const SAVE_DELAY_MS = 300

export function createPersistence(set: (state: Partial<WorkbenchStoreState>) => void) {
  let persistTimer: ReturnType<typeof setTimeout> | null = null
  let pendingPayload: string | null = null
  let persistChain: Promise<void> = Promise.resolve()
  let storeActive = true

  function writePayload(payload: string) {
    pendingPayload = payload
    persistChain = persistChain.catch(() => {}).then(async () => {
      if (!storeActive || pendingPayload !== payload) return
      set({ saveState: 'saving' })
      try {
        await api.saveConfig({ [WORKBENCH_LAYOUT_KEY]: payload }, { silent: true })
        if (!storeActive) return
        if (pendingPayload === payload) {
          pendingPayload = null
          set({ saveState: 'saved', saveError: '' })
        }
      } catch (error) {
        if (!storeActive) return
        set({
          saveState: 'error',
          saveError: error instanceof Error ? error.message : String(error),
        })
      }
    })
  }

  function schedulePersist(layout: WorkbenchLayout) {
    const payload = serializeWorkbenchLayout(layout)
    pendingPayload = payload
    if (persistTimer) clearTimeout(persistTimer)
    persistTimer = setTimeout(() => {
      persistTimer = null
      writePayload(payload)
    }, SAVE_DELAY_MS)
  }
  function cancelTimer() {
    if (persistTimer) clearTimeout(persistTimer)
    persistTimer = null
  }
  return {
    schedulePersist, writePayload, cancelTimer,
    retry(layout: WorkbenchLayout) {
      writePayload(pendingPayload ?? serializeWorkbenchLayout(layout))
    },
    activate() { storeActive = true },
    reset() {
      storeActive = false
      cancelTimer()
      pendingPayload = null
    },
  }
}
