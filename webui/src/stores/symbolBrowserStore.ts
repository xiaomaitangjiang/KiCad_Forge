import { create } from 'zustand'
import i18next from 'i18next'
import { api, asApiError } from '../api.ts'
import type { LibraryScope, TypeMutation } from '../models/api-requests.ts'
import type { SymbolRow, SymbolSortBy, SymbolSortDir } from '../models/symbol-response.ts'
import type { ComponentLibrary, DuplicateMember, InstalledPlugin, Issue, SymbolLibrary, WorkspaceSettings } from '../models/workspace.ts'
import type { EditPlan, EditReceipt, HistoryEntry, HistoryReceipt } from '../editing/transfer.ts'
import { removeFromSelection, type ObjectSelection } from '../editing/selection-model.ts'
import { createEditWriteCoordinator } from '../editing/write-coordinator.ts'
import { editingRuntime } from '../editing/runtime.ts'
import { createEditRefreshCoordinator, type RefreshRequest } from '../lib/editRefresh.ts'
import { createStatusModel } from '../lib/desktopSession.ts'
import { buildTypeMap, parseTypeList, UNCLASSIFIED_TYPE_ID, type ComponentType } from '../lib/typeMetadata.ts'
import { createClassificationModel } from '../models/classification.ts'
import { createMatchingRefresh } from '../models/matching-refresh.ts'
import { createRequestModel } from '../models/request.ts'
import { createSymbolBrowser } from '../models/symbol-browser.ts'
import { symbolQuery } from '../models/symbol-pages.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { CENTER_SETTINGS } from '../workbench/center-tree.ts'
import type { BottomProblem } from '../workbench/BottomPanel.tsx'
import { notify, openConfirm, useDialogStore } from './dialogStore.ts'
import { useWorkbenchStore } from './workbenchStore.ts'

export interface EditHistory {
  canUndo: boolean
  canRedo: boolean
  undo: HistoryEntry | null
  redo: HistoryEntry | null
  entries: HistoryEntry[]
}

export interface ScrollRequest {
  id: string
  index?: number | null
  seq: number
}

const EMPTY_HISTORY: EditHistory = {
  canUndo: false,
  canRedo: false,
  undo: null,
  redo: null,
  entries: [],
}

const VALID_SYMBOL_ISSUE_FILTERS = new Set([
  'any', 'ok', 'footprint_any', 'model_any',
  'footprint_unassigned', 'footprint_not_found', 'footprint_ambiguous', 'footprint_stale', 'footprint_check_failed',
  'model_unassigned', 'model_stale', 'model_check_failed',
])

export function activeWorkspaceId(configured: string | undefined, libraries: readonly { id: string }[]): string {
  if (configured === '') return ''
  return libraries.find((lib) => lib.id === configured)?.id ?? libraries[0]?.id ?? ''
}

function buildEngines() {
  const editCoordinator = createEditRefreshCoordinator()
  const statusModel = createStatusModel()
  const browser = createSymbolBrowser({
    read: api.symbolPage,
    verify: api.verifySymbolSelection,
    detail: api.symbol,
    onIntent: editCoordinator.mark,
    onError: () => notify(i18next.t('topbar.selectionReadFailed')),
  })
  const librariesReq = createRequestModel<SymbolLibrary[], []>()
  const pluginsReq = createRequestModel<InstalledPlugin[], []>()
  const configReq = createRequestModel<WorkspaceSettings, []>()
  const compLibrariesReq = createRequestModel<ComponentLibrary[], []>()
  const issuesReq = createRequestModel<{ scope: string; items: Issue[] } | null, [{ component_library_id?: string; library_id?: string; include_orphans?: boolean }?]>()

  const editWrites = createEditWriteCoordinator(editingRuntime, {
    history: () => useSymbolBrowserStore.getState().refreshEditHistory(),
    libraries: () => useSymbolBrowserStore.getState().loadLibrariesTracked(),
    symbols: () => browser.refresh(),
    notify: (key) => notify(i18next.t(key)),
  })

  const matchingRefresh = createMatchingRefresh({
    queryKey: () => JSON.stringify(browser.getSnapshot().query),
    status: () => statusModel.getSnapshot(),
    symbols: () => browser.refresh(),
    libraries: () => useSymbolBrowserStore.getState().loadLibrariesTracked(),
    readStatus: () => useSymbolBrowserStore.getState().loadStatusTracked(),
    begin: editWrites.begin,
    end: editWrites.end,
  })

  const classificationModel = createClassificationModel({
    classify: (scope) => api.classify(scope),
    refreshMatchingViews: (report, previous, restart) =>
      matchingRefresh.refreshMatchingViews(report, previous, restart),
    beginMatchingWrite: () => matchingRefresh.beginMatchingWrite(),
    endMatchingWrite: () => matchingRefresh.endMatchingWrite(),
    notify: (message) => notify(message),
    resetScope: () => useSymbolBrowserStore.setState({ classifyScopeSelection: null }),
    messages: {
      scopeUnavailable: () => i18next.t('matching.scopeUnavailable'),
      classifying: (scopeLabel) => i18next.t('toast.classifying', { scope: scopeLabel }),
      failed: (error) => i18next.t('toast.failed', { error }),
      failedUnknown: () => i18next.t('toast.failedUnknown'),
      invalidResponse: () => i18next.t('classifying.invalidResponse'),
      resultUnknown: (error) => i18next.t('classifying.resultUnknown', { error }),
    },
  })

  return {
    browser,
    editCoordinator,
    editWrites,
    statusModel,
    matchingRefresh,
    classificationModel,
    librariesReq,
    pluginsReq,
    configReq,
    compLibrariesReq,
    issuesReq,
  }
}

let engines = buildEngines()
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
let pasteOrigin: ReturnType<typeof engines.editCoordinator.readContext> | null = null
let compTypesGen = 0
let compTypesMutating = false
let compTypesAlive = false
let compTypesLastError: string | null = null
let runtimeActive = false

type BrowserInstance = ReturnType<typeof createSymbolBrowser>
type StatusInstance = ReturnType<typeof createStatusModel>
type EditCoordInstance = ReturnType<typeof createEditRefreshCoordinator>
type ClassificationInstance = ReturnType<typeof createClassificationModel>
type LibrariesTrackedOutcome = Awaited<ReturnType<typeof engines.librariesReq.loadTracked>>

export interface SymbolBrowserStoreState {
  browserSnap: ReturnType<BrowserInstance['getSnapshot']>
  status: ReturnType<StatusInstance['getSnapshot']>
  editRefresh: ReturnType<EditCoordInstance['getSnapshot']>
  classification: ReturnType<ClassificationInstance['getSnapshot']>

  settings: WorkspaceSettings
  configReady: boolean
  compLibraries: ComponentLibrary[]
  compLibrariesReady: boolean
  libraries: SymbolLibrary[]
  librariesError: unknown
  plugins: InstalledPlugin[]
  issues: Issue[]
  issuesScope: string
  compTypes: ComponentType[]
  typeMap: Map<string, ComponentType>
  compTypesLoading: boolean
  compTypesLoaded: boolean
  compTypesError: string | null
  compTypesStale: boolean

  editHistory: EditHistory
  scrollRequest: ScrollRequest | null
  classifyScopeSelection: string | null
  activeWorkspaceId: string

  loadConfig(): Promise<WorkspaceSettings | null>
  setSettings(next: WorkspaceSettings | ((prev: WorkspaceSettings) => WorkspaceSettings)): void
  loadCompLibraries(): Promise<ComponentLibrary[] | null>
  loadLibraries(): Promise<SymbolLibrary[] | null>
  loadLibrariesTracked(): Promise<LibrariesTrackedOutcome>
  loadPlugins(): Promise<InstalledPlugin[] | null>
  loadIssues(scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean }): Promise<Issue[] | null>
  loadStatus(): Promise<{ symbols: number; footprints: number } | null>
  loadStatusTracked(signal?: AbortSignal): Promise<ReturnType<StatusInstance['publish']>>
  beginHeartbeatStatus(): number | null
  publishHeartbeatStatus(event?: Parameters<StatusInstance['observeHeartbeat']>[0]): ReturnType<StatusInstance['observeHeartbeat']>
  reloadCompTypes(): Promise<{ status: string; types?: ComponentType[]; error?: string }>
  mutateCompType(payload: TypeMutation): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>

  currentSymbolQuery(q?: string, library?: string): ReturnType<BrowserInstance['getSnapshot']>['query']
  setSearch(q: string): void
  setTargetLib(library: string): void
  setFilter(type_id: string): void
  setIssueType(issue_type: string): void
  setIssueFilter(value: boolean | ((prev: boolean) => boolean)): void
  setSortBy(sort_by: SymbolSortBy): void
  setSortDir(sort_dir: SymbolSortDir): void
  toggleSort(col: SymbolSortBy): void
  loadSymbols(q?: string, library?: string): Promise<SymbolRow[] | null>
  loadSymbolsTracked(q?: string, library?: string): ReturnType<BrowserInstance['refresh']>
  refreshSymbols(q?: string, library?: string): Promise<SymbolRow[] | null>
  scrollToSymbol(id: string, index?: number | null): void
  clearSymbolSelection(): void
  selectSymbol: BrowserInstance['select']
  replaceSelection(next: ObjectSelection): void

  refreshEditHistory(): Promise<{ status: 'published' } | { status: 'failed'; error: string }>
  clearPendingCut(): void
  beforePasteCommit(): void
  onPasteCommitted(result: EditReceipt, plan: EditPlan | null): void
  afterHistoryApply(outcome: HistoryReceipt): Promise<void>
  runEditRefresh(request: RefreshRequest): Promise<unknown>
  retryEditRefresh(): Promise<unknown> | undefined
  dismissEditRefresh(): void

  switchWorkspace(id: string): Promise<void>
  selectLibrary(libId: string): Promise<void>
  locateSymbol(target: { symbolId: string; libraryId?: string; componentLibraryId?: string }, signal?: AbortSignal): Promise<void>
  locateDuplicate(member: DuplicateMember, signal: AbortSignal): Promise<void>
  checkCorrespondence(): Promise<void>
  selectProblem(problem: BottomProblem): Promise<void>
  filterProblemsInList(issueCode?: string): void
  selectAllSymbols(): void
  selectIssues(): void
  runAutoMatch(): void
  selectType(id: string): void
  selectUnclassified(): void
  viewUnclassifiedInScope(scopeParams: LibraryScope): void
  selectIssueType(code: string): void
  clearTypeFilter(): void
  clearIssueFilter(): void
  clearLibraryFilter(): void
  clearSearch(): void
  openSettings(): void

  confirmDeleteLib(deleteFile: boolean): Promise<void>
  deleteSymbol(sym: SymbolRow): Promise<void>
  togglePluginEnabled(plugin: InstalledPlugin): Promise<void>
  saveComponentType(payload: TypeMutation): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>
  removeComponentType(item: ComponentType): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>

  setClassifyScopeSelection(key: string | null): void
  openClassify(): void
  closeClassifyScope(): void
  closeClassifyResult(): boolean
  runClassify(scope: { key: string; label: string; params: LibraryScope } | undefined): Promise<void>
  refreshClassifyViews(restart?: boolean): Promise<unknown>

  activateRuntime(): void
  deactivateRuntime(): void
}

function syncActiveWorkspace(settings: WorkspaceSettings, compLibraries: ComponentLibrary[]) {
  return activeWorkspaceId(settings.active_component_library, compLibraries)
}

export const useSymbolBrowserStore = create<SymbolBrowserStoreState>((set, get) => {
  const readEditQuery = () => {
    const { q, library, component_library_id, type_id, issue_only } = engines.browser.getSnapshot().query
    return { search: q, targetLib: library, workspace: component_library_id, filter: type_id, issueOnly: issue_only }
  }

  const editRefreshPresenter = {
    applyQuery(targetLibraryId: string) {
      engines.browser.setQuery({ q: '', library: targetLibraryId || '', type_id: '', issue_only: false }, { silent: true })
    },
    select(ids: string[], location?: { id: string; index?: number | null }) {
      engines.browser.replaceSelection({ ids, activeId: ids[0], anchorId: ids[0] })
      if (ids[0]) {
        const index = location?.id === ids[0] ? location.index : undefined
        get().scrollToSymbol(ids[0], index)
      }
    },
  }

  async function readCompTypes(gen: number) {
    try {
      const data = await api.compTypes()
      if (!compTypesAlive || gen !== compTypesGen) return { status: 'superseded' }
      const parsed = parseTypeList(data)
      if (!parsed.ok) throw new Error(parsed.error)
      compTypesLastError = null
      set({
        compTypes: parsed.list,
        typeMap: buildTypeMap(parsed.list),
        compTypesError: null,
        compTypesLoaded: true,
        compTypesStale: false,
      })
      return { status: 'published', types: parsed.list }
    } catch (cause) {
      if (!compTypesAlive || gen !== compTypesGen) return { status: 'superseded' }
      const message = cause instanceof Error ? cause.message : String(cause)
      compTypesLastError = message
      set({ compTypesError: message })
      return { status: 'failed', error: message }
    } finally {
      if (compTypesAlive && gen === compTypesGen) set({ compTypesLoading: false })
    }
  }

  function startCompTypesRead() {
    const gen = ++compTypesGen
    set({ compTypesLoading: true })
    return gen
  }

  return {
    browserSnap: engines.browser.getSnapshot(),
    status: engines.statusModel.getSnapshot(),
    editRefresh: engines.editCoordinator.getSnapshot(),
    classification: engines.classificationModel.getSnapshot(),

    settings: {},
    configReady: false,
    compLibraries: [],
    compLibrariesReady: false,
    libraries: [],
    librariesError: null,
    plugins: [],
    issues: [],
    issuesScope: '',
    compTypes: [],
    typeMap: buildTypeMap([]),
    compTypesLoading: false,
    compTypesLoaded: false,
    compTypesError: null,
    compTypesStale: false,

    editHistory: EMPTY_HISTORY,
    scrollRequest: null,
    classifyScopeSelection: null,
    activeWorkspaceId: '',

    async loadConfig() {
      const current = engines
      const data = await current.configReq.load(api.loadConfig)
      if (!runtimeActive || engines !== current) return data ?? null
      if (data !== null && data !== undefined) {
        const compLibraries = get().compLibraries
        set({
          settings: data,
          configReady: true,
          activeWorkspaceId: syncActiveWorkspace(data, compLibraries),
        })
        const wb = useWorkbenchStore.getState()
        if (!wb.hydrated) wb.hydrate(data['workbench.layout.v1'])
      }
      return data ?? null
    },

    setSettings(next) {
      const prev = get().settings
      const resolved = typeof next === 'function' ? next(prev) : next
      set({
        settings: resolved,
        activeWorkspaceId: syncActiveWorkspace(resolved, get().compLibraries),
      })
    },

    async loadCompLibraries() {
      const current = engines
      const data = await current.compLibrariesReq.load(api.compLibraries)
      if (!runtimeActive || engines !== current) return data ?? null
      const snap = current.compLibrariesReq.getSnapshot()
      const list = Array.isArray(data) ? data : (Array.isArray(snap.data) ? snap.data : get().compLibraries)
      set({
        compLibraries: list,
        compLibrariesReady: snap.data !== null || Boolean(snap.error),
        activeWorkspaceId: syncActiveWorkspace(get().settings, list),
      })
      return data ?? null
    },

    async loadLibraries() {
      const current = engines
      const data = await current.librariesReq.load(api.libraries, undefined, Array.isArray)
      if (!runtimeActive || engines !== current) return data ?? null
      const snap = current.librariesReq.getSnapshot()
      set({
        libraries: Array.isArray(snap.data) ? snap.data : [],
        librariesError: snap.error,
      })
      return data ?? null
    },

    async loadLibrariesTracked() {
      const current = engines
      const outcome = await current.librariesReq.loadTracked(api.libraries, [], Array.isArray)
      if (runtimeActive && engines === current) {
        const snap = current.librariesReq.getSnapshot()
        set({
          libraries: Array.isArray(snap.data) ? snap.data : [],
          librariesError: snap.error,
        })
      }
      return outcome
    },

    async loadPlugins() {
      const current = engines
      const data = await current.pluginsReq.load(api.plugins)
      if (!runtimeActive || engines !== current) return data ?? null
      const snap = current.pluginsReq.getSnapshot()
      set({ plugins: Array.isArray(snap.data) ? snap.data : [] })
      return data ?? null
    },

    async loadIssues(scope) {
      const current = engines
      const wsId = get().activeWorkspaceId
      const data = await current.issuesReq.load(
        async (arg) => {
          const target = arg ?? (wsId ? { component_library_id: wsId } : {})
          const list = await api.check(target)
          if (!Array.isArray(list)) return null
          return { scope: wsId, items: list }
        },
        [scope],
        (value) => value !== null && Array.isArray(value.items),
      )
      if (!runtimeActive || engines !== current) return data ? data.items : null
      const snap = current.issuesReq.getSnapshot().data
      const currentWs = get().activeWorkspaceId
      set({
        issues: snap && snap.scope === currentWs ? snap.items : [],
        issuesScope: snap?.scope ?? '',
      })
      return data ? data.items : null
    },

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

    reloadCompTypes() {
      return readCompTypes(startCompTypesRead())
    },

    async mutateCompType(payload: TypeMutation) {
      if (compTypesMutating) return { ok: false, busy: true }
      const state = get()
      if (state.compTypesStale || !state.compTypesLoaded) {
        return { ok: false, blocked: true, error: compTypesLastError || '' }
      }
      compTypesMutating = true
      compTypesGen += 1
      set({ compTypesLoading: false })
      try {
        let response
        try {
          response = await api.saveComponentType(payload)
        } catch (cause) {
          return { ok: false, error: cause instanceof Error ? cause.message : String(cause) }
        }
        if (!compTypesAlive) return { ok: false, error: '' }
        if (!response?.ok) {
          return {
            ok: false,
            error: response?.error || '',
            references: response?.references || 0,
          }
        }
        const id = response.id || ('id' in payload ? payload.id : '')
        set({ compTypesStale: true })
        const fresh = await readCompTypes(startCompTypesRead())
        if (fresh.status === 'published') return { ok: true, id }
        if (fresh.status === 'superseded') {
          return { ok: true, id, refreshError: get().compTypesStale ? (compTypesLastError || '') : '' }
        }
        return { ok: true, id, refreshError: fresh.error || compTypesLastError || '' }
      } finally {
        compTypesMutating = false
      }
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

    async refreshEditHistory() {
      const current = engines
      try {
        const history = await api.history()
        if (!history?.ok) {
          return { status: 'failed' as const, error: history?.error || '' }
        }
        if (runtimeActive && engines === current) {
          set({
            editHistory: {
              canUndo: history.can_undo === true,
              canRedo: history.can_redo === true,
              undo: history.undo || null,
              redo: history.redo || null,
              entries: Array.isArray(history.entries) ? history.entries : [],
            },
          })
        }
        return { status: 'published' as const }
      } catch (error) {
        return { status: 'failed' as const, error: asApiError(error).message }
      }
    },

    clearPendingCut() {
      const cut = useDialogStore.getState().pendingCut
      useDialogStore.getState().setPendingCut(null)
      if (cut?.token) api.clearCut(cut.token).catch(() => {})
      notify(i18next.t('topbar.cutCleared'))
    },

    beforePasteCommit() {
      pasteOrigin = engines.editCoordinator.readContext()
    },

    onPasteCommitted(result: EditReceipt, plan: EditPlan | null) {
      const dialog = useDialogStore.getState()
      const isMove = dialog.pasteIntent?.mode === 'move'
      dialog.setPasteIntent(null)
      if (isMove) dialog.setPendingCut(null)
      const rows = isMove
        ? (Array.isArray(result?.moved) ? result.moved : [])
        : (Array.isArray(result?.created) ? result.created : [])
      const ids = rows.map((item) => (typeof item === 'string' ? item : item?.uuid)).filter(Boolean)
      const targetLibraryId = plan?.target?.library_id || engines.browser.getSnapshot().query.library || ''
      const start = pasteOrigin
      const end = engines.editCoordinator.readContext()
      const locate = start?.intentEpoch === end.intentEpoch && start?.workspaceId === end.workspaceId
        && start?.route === end.route
      void get().runEditRefresh({
        kind: isMove ? 'move' : 'paste',
        ids: locate ? ids : [],
        query: locate ? { search: '', targetLib: targetLibraryId } : readEditQuery(),
        targetLibraryId: locate ? targetLibraryId : '',
        locate,
        requireAll: locate,
        successKey: isMove ? 'topbar.moveSuccess' : 'topbar.pasteSuccess',
        successParams: { count: rows.length || ids.length },
      })
    },

    async afterHistoryApply(outcome: HistoryReceipt) {
      useDialogStore.getState().setPendingCut(null)
      const ids = (Array.isArray(outcome?.restored) ? outcome.restored : [])
        .map((item) => item?.uuid).filter(Boolean)
      await get().runEditRefresh({
        kind: outcome?.kind || 'history',
        ids,
        query: readEditQuery(),
        targetLibraryId: '',
        locate: false,
        requireAll: false,
        successKey: null,
      })
    },

    async runEditRefresh(request: RefreshRequest) {
      const current = engines.browser.getSnapshot().query
      const query = request.locate
        ? symbolQuery({ library: request.targetLibraryId, component_library_id: current.component_library_id })
        : symbolQuery({
          ...current,
          q: request.query?.search ?? current.q,
          library: request.query?.targetLib ?? current.library,
        })
      return engines.editCoordinator.run(
        request,
        {
          libraries: get().loadLibrariesTracked,
          status: get().loadStatusTracked,
          history: get().refreshEditHistory,
          symbols: () => engines.browser.readRefreshLocation(query, request.ids),
        },
        editRefreshPresenter,
        notify,
        (key, params) => i18next.t(key, params as Record<string, unknown>),
      )
    },

    retryEditRefresh() {
      const request = engines.editCoordinator.retry(readEditQuery())
      if (request) return get().runEditRefresh(request)
      return undefined
    },

    dismissEditRefresh() { engines.editCoordinator.dismiss() },

    async switchWorkspace(id: string) {
      useWorkbenchStore.getState().ensureHomeOpen()
      get().setSettings((prev) => ({ ...prev, active_component_library: id }))
      void get().loadLibraries()
      await engines.browser.switchWorkspace(id, () => api.saveConfig({ active_component_library: id }))
    },

    async selectLibrary(libId: string) {
      useWorkbenchStore.getState().ensureHomeOpen()
      engines.browser.setQuery({ type_id: '', library: libId })
      engines.browser.clear()
      void get().loadSymbols(engines.browser.getSnapshot().query.q, libId)
    },

    async locateSymbol(target, signal) {
      const before = JSON.stringify(get().currentSymbolQuery())
      const query = symbolQuery({
        library: target.libraryId || '',
        component_library_id: target.componentLibraryId ?? '',
      })
      const { page, commit } = await engines.browser.pages.readLocation(query, target.symbolId, signal)
      if (signal?.aborted) return
      if (before !== JSON.stringify(get().currentSymbolQuery()) || !page.items.some((row) => row.id === target.symbolId)
          || !commit()) throw new Error(i18next.t('duplicates.locateFailed'))
      useWorkbenchStore.getState().ensureHomeOpen()
      engines.browser.setQuery(query)
      if (target.componentLibraryId !== undefined) {
        get().setSettings((previous) => ({ ...previous, active_component_library: target.componentLibraryId || '' }))
      }
      engines.browser.replaceSelection({ ids: [target.symbolId], activeId: target.symbolId, anchorId: target.symbolId })
      get().scrollToSymbol(target.symbolId, page.located_index)
    },

    async locateDuplicate(member: DuplicateMember, signal: AbortSignal) {
      await get().locateSymbol({
        symbolId: member.id,
        libraryId: member.library_id,
        componentLibraryId: member.component_library_id || '',
      }, signal)
    },

    async checkCorrespondence() {
      const wsId = get().activeWorkspaceId
      const list = await get().loadIssues(wsId ? { component_library_id: wsId } : {})
      if (!list) { notify(i18next.t('toast.loadFailed')); return }
      if (list.length > 0) useWorkbenchStore.getState().openBottomPanel('problems')
      else notify(i18next.t('toast.noIssues'))
    },

    async selectProblem(problem: BottomProblem) {
      if (!problem.symbolId) return
      try {
        await get().locateSymbol({
          symbolId: problem.symbolId,
          libraryId: problem.libraryId || '',
          componentLibraryId: problem.componentLibraryId ?? get().activeWorkspaceId,
        })
      } catch {
        notify(i18next.t('workbench.problemLocateFailed'))
      }
    },

    filterProblemsInList(issueCode?: string) {
      useWorkbenchStore.getState().ensureHomeOpen()
      const target = issueCode && VALID_SYMBOL_ISSUE_FILTERS.has(issueCode) ? issueCode : 'any'
      engines.browser.setQuery({ issue_type: target, type_id: '' })
      engines.browser.clear()
    },

    selectAllSymbols() {
      useWorkbenchStore.getState().ensureHomeOpen()
      void engines.browser.showAll()
    },

    selectIssues() {
      useWorkbenchStore.getState().ensureHomeOpen()
      get().setIssueFilter((prev) => !prev)
      engines.browser.setQuery({ type_id: '' })
      engines.browser.clear()
    },

    runAutoMatch() {
      useDialogStore.getState().setAutoMatchOpen(true)
      engines.browser.clear()
    },

    selectType(id: string) {
      useWorkbenchStore.getState().ensureHomeOpen()
      engines.browser.setQuery({ type_id: id })
      engines.browser.clear()
    },

    selectUnclassified() {
      useWorkbenchStore.getState().ensureHomeOpen()
      engines.browser.setQuery({ type_id: UNCLASSIFIED_TYPE_ID, issue_type: '', issue_only: false })
      engines.browser.clear()
    },

    viewUnclassifiedInScope(scopeParams: LibraryScope) {
      const state = get()
      const nextLibId = scopeParams.library_id || ''
      const ownerPkgId = nextLibId
        ? (state.libraries.find((lib) => lib.id === nextLibId)?.component_library_id ?? scopeParams.component_library_id ?? '')
        : (scopeParams.component_library_id || '')
      useWorkbenchStore.getState().ensureHomeOpen()
      const workspaceChanged = ownerPkgId !== state.activeWorkspaceId
      state.setSettings((prev) => ({ ...prev, active_component_library: ownerPkgId }))
      if (workspaceChanged) {
        void api.saveConfig({ active_component_library: ownerPkgId }).catch(() => {})
      }
      engines.browser.setQuery({
        q: '',
        component_library_id: ownerPkgId,
        library: nextLibId,
        type_id: UNCLASSIFIED_TYPE_ID,
        issue_type: '',
        issue_only: false,
      })
      engines.browser.clear()
    },

    selectIssueType(code: string) {
      useWorkbenchStore.getState().ensureHomeOpen()
      engines.browser.setQuery({ issue_type: code })
      engines.browser.clear()
    },

    clearTypeFilter() {
      engines.browser.setQuery({ type_id: '' })
      engines.browser.clear()
    },

    clearIssueFilter() {
      engines.browser.setQuery({ issue_type: '' })
      engines.browser.clear()
    },

    clearLibraryFilter() {
      engines.browser.setQuery({ library: '' })
      engines.browser.clear()
      void get().loadSymbols(engines.browser.getSnapshot().query.q, '')
    },

    clearSearch() {
      engines.browser.setQuery({ q: '' })
      void get().loadSymbols('', engines.browser.getSnapshot().query.library)
    },

    openSettings() {
      void get().loadConfig()
      useWorkbenchStore.getState().selectPage(CENTER_SETTINGS)
    },

    async confirmDeleteLib(deleteFile: boolean) {
      const req = useDialogStore.getState().pendingDeleteLib
      if (!req) return
      useDialogStore.getState().setPendingDeleteLib(null)
      const { kind, lib } = req
      const dropTarget = () => {
        if (engines.browser.getSnapshot().query.library === lib.id) engines.browser.setQuery({ library: '' })
      }
      if (kind === 'symbol') {
        const r = await api.deleteLibrary(lib.id, deleteFile)
        if (r?.ok) {
          notify(deleteFile
            ? i18next.t('toast.deleted', { name: lib.name, extra: r.deleted_file ? ' (+file)' : '' })
            : i18next.t('toast.removed', { name: lib.name }))
          void get().loadLibraries(); dropTarget(); void get().refreshSymbols()
        } else notify(r?.error || i18next.t('toast.failedUnknown'))
      } else {
        const r = await api.saveCompLibrary({ action: 'remove', id: lib.id })
        if (r?.ok) {
          notify(i18next.t('toast.removed', { name: lib.name }))
          void get().loadLibraries(); dropTarget(); void get().refreshSymbols()
        } else notify(r?.error || i18next.t('toast.failedUnknown'))
      }
    },

    async deleteSymbol(sym: SymbolRow) {
      if (!(await openConfirm(i18next.t('confirm.deleteSymbol', { name: sym.name })))) return
      if (!engines.editWrites.begin()) return
      try {
        const r = await api.deleteSymbol(sym.id)
        if (r?.ok) {
          notify(i18next.t('toast.deleted', { name: '', extra: '' }))
          engines.browser.replaceSelection(removeFromSelection(engines.browser.getSnapshot().selection, sym.id))
          void get().refreshSymbols(); void get().loadStatus(); void get().refreshEditHistory()
        } else notify(r?.error || i18next.t('toast.failedUnknown'))
      } catch (cause) {
        notify(asApiError(cause).message || i18next.t('toast.failedUnknown'))
      } finally {
        engines.editWrites.end()
      }
    },

    async togglePluginEnabled(plugin: InstalledPlugin) {
      const next = plugin.enabled === false
      try {
        await appPluginRuntime.loader.setEnabled(plugin.id, next)
        await get().loadPlugins()
        notify(i18next.t(next ? 'plugin.enabled' : 'plugin.disabled'))
      } catch (error) {
        notify(asApiError(error).message)
      }
    },

    async saveComponentType(payload: TypeMutation) {
      const r = await get().mutateCompType(payload)
      if (r.ok && payload.action === 'add') notify(i18next.t('toast.added', { name: payload.name }))
      return r
    },

    async removeComponentType(item: ComponentType) {
      const r = await get().mutateCompType({ action: 'remove', id: item.id })
      if (r.ok) notify(i18next.t('toast.removed', { name: item.name }))
      else if (r.blocked) notify(r.error || i18next.t('types.writeBlocked'))
      else notify(r.references ? i18next.t('toast.typeInUse', { count: r.references }) : (r.error || i18next.t('toast.failedUnknown')))
      return r
    },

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
      compTypesAlive = true
      engines.statusModel.activate()
      engines.librariesReq.activate()
      engines.pluginsReq.activate()
      engines.configReq.activate()
      engines.compLibrariesReq.activate()
      engines.issuesReq.activate()
    },

    deactivateRuntime() {
      runtimeActive = false
      compTypesAlive = false
      compTypesGen += 1
      compTypesMutating = false
      compTypesLastError = null
      pasteOrigin = null
      engines.statusModel.dispose()
      engines.librariesReq.invalidate()
      engines.pluginsReq.invalidate()
      engines.configReq.invalidate()
      engines.compLibrariesReq.invalidate()
      engines.issuesReq.invalidate()
      engines.browser.invalidate()
      engines.editCoordinator.dismiss()
      engines = buildEngines()
      bindEngineSubscriptions()
      set({
        browserSnap: engines.browser.getSnapshot(),
        status: engines.statusModel.getSnapshot(),
        editRefresh: engines.editCoordinator.getSnapshot(),
        classification: engines.classificationModel.getSnapshot(),
        settings: {},
        configReady: false,
        compLibraries: [],
        compLibrariesReady: false,
        libraries: [],
        librariesError: null,
        plugins: [],
        issues: [],
        issuesScope: '',
        compTypes: [],
        typeMap: buildTypeMap([]),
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
