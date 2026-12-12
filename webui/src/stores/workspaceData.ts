import type { ComponentLibrary, WorkspaceSettings } from '../models/workspace.ts'
import { queryClient } from '../lib/queryClient.ts'
import { queryKeys } from '../queries/queryKeys.ts'
import { fetchWorkspaceCompLibraries, fetchWorkspaceConfig, fetchWorkspaceIssues, fetchWorkspaceLibraries, fetchWorkspacePlugins } from '../queries/useWorkspaceQueries.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'
import type { SymbolBrowserStoreState } from '../stores/browserState.ts'
import type { BrowserEngines } from '../stores/browserEngines.ts'
import { readSettings, readCompLibraries } from '../queries/useWorkspaceQueries.ts'

export function activeWorkspaceId(configured: string | undefined, libraries: readonly { id: string }[]): string {
  if (configured === '') return ''
  return libraries.find((lib) => lib.id === configured)?.id ?? libraries[0]?.id ?? ''
}

function syncActiveWorkspace(settings: WorkspaceSettings, compLibraries: ComponentLibrary[]) {
  return activeWorkspaceId(settings.active_component_library, compLibraries)
}


type Actions = Pick<SymbolBrowserStoreState,
  'loadConfig' | 'setSettings' | 'loadCompLibraries' | 'loadLibraries' |
  'loadLibrariesTracked' | 'loadPlugins' | 'loadIssues'>

export function workspaceData(get: () => SymbolBrowserStoreState, engines: BrowserEngines, set: (patch: Partial<SymbolBrowserStoreState>) => void, isActive: () => boolean): Actions {
  return {
    async loadConfig() {
      const current = engines.browser
      const outcome = await fetchWorkspaceConfig()
      if (!isActive() || engines.browser !== current) return outcome.status === 'published' ? outcome.data : null
      if (outcome.status === 'published' && outcome.data !== null && outcome.data !== undefined) {
        const compLibraries = readCompLibraries()
        set({
          configReady: true,
          activeWorkspaceId: syncActiveWorkspace(outcome.data, compLibraries),
        })
        const wb = useWorkbenchStore.getState()
        if (!wb.hydrated) wb.hydrate(outcome.data['workbench.layout.v1'])
        return outcome.data
      }
      return null
    },

    setSettings(next) {
      const prev = readSettings()
      const resolved = typeof next === 'function' ? next(prev) : next
      queryClient.setQueryData(queryKeys.settings, resolved)
      set({
        activeWorkspaceId: syncActiveWorkspace(resolved, readCompLibraries()),
      })
    },

    async loadCompLibraries() {
      const current = engines.browser
      const outcome = await fetchWorkspaceCompLibraries()
      if (!isActive() || engines.browser !== current) return outcome.status === 'published' ? outcome.data : null
      if (outcome.status === 'published') {
        const list = Array.isArray(outcome.data) ? outcome.data : readCompLibraries()
        set({
          compLibrariesReady: true,
          activeWorkspaceId: syncActiveWorkspace(readSettings(), list),
        })
        return outcome.data
      }
      if (outcome.status === 'failed') {
        set({ compLibrariesReady: true })
      }
      return null
    },

    async loadLibraries() {
      const outcome = await get().loadLibrariesTracked()
      return outcome.status === 'published' ? outcome.data : null
    },

    async loadLibrariesTracked() {
      const current = engines.browser
      const outcome = await fetchWorkspaceLibraries()
      if (isActive() && engines.browser === current) {
        if (outcome.status === 'published') {
          set({ librariesError: null })
        } else if (outcome.status === 'failed') {
          set({ librariesError: outcome.error })
        }
      }
      return outcome
    },

    async loadPlugins() {
      const current = engines.browser
      const outcome = await fetchWorkspacePlugins()
      if (!isActive() || engines.browser !== current) return outcome.status === 'published' ? outcome.data : null
      if (outcome.status === 'published') {
        return outcome.data
      }
      return null
    },

    async loadIssues(scope) {
      const current = engines.browser
      const wsId = get().activeWorkspaceId
      const outcome = await fetchWorkspaceIssues(wsId, scope)
      if (!isActive() || engines.browser !== current) return outcome.status === 'published' ? outcome.data : null
      if (outcome.status === 'published') {
        return outcome.data
      }
      return null
    },

  }
}
