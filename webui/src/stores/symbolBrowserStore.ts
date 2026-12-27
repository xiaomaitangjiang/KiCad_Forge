import { create } from 'zustand'
import { api } from '../api.ts'
import type { SymbolSortBy, SymbolSortDir } from '../models/symbol-response.ts'
import { resetTrackedQueries } from '../queries/useWorkspaceQueries.ts'
import type { SymbolBrowserStoreState, EditHistory } from '../stores/browserState.ts'
import { createComponentTypes } from '../models/component-types.ts'
import { buildEngines } from './browserEngines.ts'
import { editActions } from '../editing/browserEditActions.ts'
import { workspaceActions } from '../app/workspaceActions.ts'
import { workspaceData } from './workspaceData.ts'

const EMPTY_HISTORY: EditHistory = {
  canUndo: false,
  canRedo: false,
  undo: null,
  redo: null,
  entries: [],
}

const newEngines = (): ReturnType<typeof buildEngines> => buildEngines(() => useSymbolBrowserStore.getState(), patch => useSymbolBrowserStore.setState(patch))
let engines = newEngines()
let engineUnsubs: (() => void)[] = []

function bindEngineSubscriptions() {
  for (const off of engineUnsubs) off()
  const current = engines
  engineUnsubs = [
    current.browser.subscribe(() => {
      if (engines !== current) return
      useSymbolBrowserStore.setState({ browserSnap: current.browser.getSnapshot() })
    }),
    current.statusModel.subscribe((snap) => {
      if (engines !== current) return
      useSymbolBrowserStore.setState({ status: snap })
      current.classificationModel.reconcileStatus(snap)
    }),
    current.editCoordinator.subscribe(() => {
      if (engines !== current) return
      useSymbolBrowserStore.setState({ editRefresh: current.editCoordinator.getSnapshot() })
    }),
    current.classificationModel.subscribe(() => {
      if (engines !== current) return
      useSymbolBrowserStore.setState({ classification: current.classificationModel.getSnapshot() })
    }),
  ]
}

export const domainEngines = {
  get browser() { return engines.browser },
  get editCoordinator() { return engines.editCoordinator },
  get editWrites() { return engines.editWrites },
  get statusModel() { return engines.statusModel },
  get matchingRefresh() { return engines.matchingRefresh },
  get classificationModel() { return engines.classificationModel },
}

let scrollSeq = 0
let runtimeActive = false

export const useSymbolBrowserStore = create<SymbolBrowserStoreState>((set, get) => {
  const types = createComponentTypes(get, set)
  const { resetPasteOrigin, ...edits } = editActions(get, domainEngines, set, () => runtimeActive)
  return {
    browserSnap: engines.browser.getSnapshot(),
    status: engines.statusModel.getSnapshot(),
    editRefresh: engines.editCoordinator.getSnapshot(),
    classification: engines.classificationModel.getSnapshot(),

    configReady: false,
    compLibrariesReady: false,
    librariesError: null,
    compTypesLoading: false,
    compTypesLoaded: false,
    compTypesError: null,
    compTypesStale: false,

    editHistory: EMPTY_HISTORY,
    scrollRequest: null,
    classifyScopeSelection: null,
    activeWorkspaceId: '',

    ...edits,
    ...workspaceActions(get, domainEngines),
    ...workspaceData(get, domainEngines, set, () => runtimeActive),
    reloadCompTypes: types.reloadCompTypes,
    mutateCompType: types.mutateCompType,
    async loadStatusTracked(signal?: AbortSignal) {
      const current = engines
      const token = current.statusModel.beginRead()
      try {
        const payload = await api.status(signal)
        if (signal?.aborted) return current.statusModel.abortRead(token)
        return current.statusModel.publish(token, payload)
      } catch (error) {
        if (signal?.aborted) return current.statusModel.abortRead(token)
        return current.statusModel.fail(token, error)
      }
    },

    async loadStatus() {
      const outcome = await get().loadStatusTracked()
      return outcome.status === 'published' && 'data' in outcome ? outcome.data : null
    },

    beginHeartbeatStatus() {
      return engines.statusModel.beginHeartbeat()
    },

    publishHeartbeatStatus(event) {
      return engines.statusModel.observeHeartbeat(event)
    },

    currentSymbolQuery(q?: string, library?: string) {
      const current = engines.browser.getSnapshot().query
      return { ...current, q: q ?? current.q, library: library ?? current.library }
    },

    setSearch(q: string) { engines.browser.setQuery({ q }) },
    setTargetLib(library: string) { engines.browser.setQuery({ library }) },
    setFilter(type_id: string) { engines.browser.setQuery({ type_id }) },
    setIssueType(issue_type: string) { engines.browser.setQuery({ issue_type }) },
    setIssueFilter(value) {
      const current = engines.browser.getSnapshot().query
      const prev = Boolean(current.issue_type && current.issue_type !== 'ok')
      const next = typeof value === 'function' ? value(prev) : value
      engines.browser.setQuery({ issue_type: next ? 'any' : '' })
    },
    setSortBy(sort_by: SymbolSortBy) { engines.browser.setQuery({ sort_by }) },
    setSortDir(sort_dir: SymbolSortDir) { engines.browser.setQuery({ sort_dir }) },
    toggleSort(col: SymbolSortBy) {
      const current = engines.browser.getSnapshot().query
      if (current.sort_by === col) {
        engines.browser.setQuery({ sort_dir: current.sort_dir === 'asc' ? 'desc' : 'asc' })
      } else {
        engines.browser.setQuery({ sort_by: col, sort_dir: 'asc' })
      }
    },

    loadSymbolsTracked(q?: string, library?: string) {
      return engines.browser.refresh(q, library)
    },

    async loadSymbols(q?: string, library?: string) {
      const result = await engines.browser.refresh(q, library)
      return result.status === 'published' ? result.data : null
    },

    async refreshSymbols(q?: string, library?: string) {
      const result = await engines.browser.refresh(q, library)
      return result.status === 'published' ? result.data : null
    },

    scrollToSymbol(id: string, index?: number | null) {
      set({ scrollRequest: { id, index, seq: ++scrollSeq } })
    },

    clearSymbolSelection() { engines.browser.clear() },
    selectSymbol(id, modifiers) { return engines.browser.select(id, modifiers) },
    replaceSelection(next) { engines.browser.replaceSelection(next) },

    setClassifyScopeSelection(key: string | null) {
      set({ classifyScopeSelection: key })
    },

    openClassify() { engines.classificationModel.openScope() },
    closeClassifyScope() { engines.classificationModel.closeScope() },
    closeClassifyResult() { return engines.classificationModel.closeResult() },
    runClassify(scope) { return engines.classificationModel.run(scope) },
    refreshClassifyViews(restart = false) { return engines.classificationModel.refreshViews(restart) },

    activateRuntime() {
      runtimeActive = true
      types.activate()
      engines.statusModel.activate()
    },

    deactivateRuntime() {
      runtimeActive = false
      types.dispose()
      resetPasteOrigin()
      engines.statusModel.dispose()
      resetTrackedQueries()
      engines.browser.invalidate()
      engines.editCoordinator.dismiss()
      engines = newEngines()
      bindEngineSubscriptions()
      set({
        browserSnap: engines.browser.getSnapshot(),
        status: engines.statusModel.getSnapshot(),
        editRefresh: engines.editCoordinator.getSnapshot(),
        classification: engines.classificationModel.getSnapshot(),
        configReady: false,
        compLibrariesReady: false,
        librariesError: null,
        compTypesLoading: false,
        compTypesLoaded: false,
        compTypesError: null,
        compTypesStale: false,
        editHistory: EMPTY_HISTORY,
        scrollRequest: null,
        classifyScopeSelection: null,
        activeWorkspaceId: '',
      })
    },
  }
})

bindEngineSubscriptions()

export const useSelectedSymbol = () => useSymbolBrowserStore((s) => s.browserSnap.selected)
export const useSelectionIds = () => useSymbolBrowserStore((s) => s.browserSnap.selection.ids)
export const useSymbolQuery = () => useSymbolBrowserStore((s) => s.browserSnap.query)
export const useLibraryStats = () => useSymbolBrowserStore((s) => s.status)
export const useEditRefreshNotice = () => useSymbolBrowserStore((s) => s.editRefresh)
export const useClassificationSnapshot = () => useSymbolBrowserStore((s) => s.classification)
export const useActiveWorkspaceId = () => useSymbolBrowserStore((s) => s.activeWorkspaceId)
