import { WORKBENCH_WORKSPACE_VIEW } from '../workbench/layout.ts'
import i18next from 'i18next'
import { asApiError, setLoadingCallback } from '../api.ts'
import { isUncertainWriteError } from '../editing/command-service.ts'
import { editFeedback } from '../editing/feedback.ts'
import { createObjectCommands } from '../editing/object-commands.ts'
import { editingRuntime } from '../editing/runtime.ts'
import type { HistoryEntry } from '../editing/transfer.ts'
import { desktopEvents, watchDesktopData } from '../lib/desktopEvents.ts'
import { startDesktopSession } from '../lib/desktopSession.ts'
import { committedRefreshOutcome } from '../lib/typeMatching.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { recoverTasks } from '../plugin-host/task-recovery.ts'
import { CENTER_HOME } from '../workbench/center-tree.ts'
import { notify, useDialogStore } from '../stores/dialogStore.ts'
import { domainEngines, useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'

let activeCleanup: (() => void) | null = null
let runEpoch = 0

function historyLabel(entry: HistoryEntry | null): string {
  if (!entry) return ''
  const key = entry.kind === 'move' ? 'topbar.historyMove' : 'topbar.historyPaste'
  return i18next.t(key, { count: entry.count ?? 0 })
}

export function startAppRuntime(): () => void {
  if (activeCleanup) activeCleanup()
  const epoch = ++runEpoch

  const wb = useWorkbenchStore.getState()
  const sb = useSymbolBrowserStore.getState()
  const { browser, editCoordinator, editWrites, matchingRefresh } = domainEngines

  wb.activatePersistence()
  wb.syncDarkFromStorage()
  sb.activateRuntime()

  setLoadingCallback((loading) => useWorkbenchStore.getState().setGlobalLoading(loading))

  // 1. Install editing runtime and object provider without React stale-closure refs.
  editingRuntime.setOnResult((result) => {
    const message = editFeedback(result, (key, params) => i18next.t(key, params as Record<string, unknown>))
    if (message) notify(message)
  })
  editingRuntime.setOnError((error, commandId) => {
    if (!commandId) { notify(asApiError(error).message); return }
    if (isUncertainWriteError(error)) void editWrites.reconcile()
  })
  const uninstallEditing = editingRuntime.install()

  editingRuntime.setObjectProvider({
    getState: () => {
      const live = browser.getSnapshot()
      const homeActive = useWorkbenchStore.getState().center.active === CENTER_HOME
      const { pasteIntent, pendingCut } = useDialogStore.getState()
      const { editHistory } = useSymbolBrowserStore.getState()
      return {
        domain: 'symbols',
        supported: homeActive && !pasteIntent,
        count: live.selection.ids.length,
        total: live.shown ? live.page.total ?? 0 : 0,
        resultsComplete: live.allLoaded,
        writable: live.selectionWritable,
        busy: false,
        unsupported: [],
        clipboard: { kind: 'unknown' },
        pendingCutCount: pendingCut?.ids.length ?? 0,
        history: {
          undoLabel: historyLabel(editHistory.undo),
          redoLabel: historyLabel(editHistory.redo),
          undoable: editHistory.canUndo,
          redoable: editHistory.canRedo,
        },
      }
    },
    handlers: createObjectCommands({
      selectAll: browser.selectAll,
      getIds: () => browser.getSnapshot().selection.ids,
      getCut: () => useDialogStore.getState().pendingCut,
      updateCut: (intent) => useDialogStore.getState().setPendingCut(intent),
      setPasteIntent: (intent) => useDialogStore.getState().setPasteIntent(intent),
      translate: (key, params) => i18next.t(key, params as Record<string, unknown>),
      afterHistoryApply: (outcome) => useSymbolBrowserStore.getState().afterHistoryApply(outcome),
    }),
  })

  // 2. Wire plugin refresh contract and start plugin discovery.
  const requirePublished = async (read: Promise<unknown>, source: string) => {
    const outcome = committedRefreshOutcome(await Promise.allSettled([read]), [source])
    if (outcome.status !== 'published') {
      throw new Error(outcome.details[0]?.error || `Refresh ${source} ${outcome.status}`)
    }
  }
  appPluginRuntime.setRefresh({
    symbols: () => requirePublished(useSymbolBrowserStore.getState().loadSymbolsTracked(), 'symbols'),
    libraries: () => requirePublished(useSymbolBrowserStore.getState().loadLibrariesTracked(), 'libraries'),
    status: () => requirePublished(useSymbolBrowserStore.getState().loadStatusTracked(), 'status'),
    componentLibraries: () => useSymbolBrowserStore.getState().loadCompLibraries(),
  })

  // StrictMode may retire this runtime before the loader caches its first promise.
  void Promise.resolve().then(() => {
    if (epoch !== runEpoch) return
    return appPluginRuntime.start(sb.loadPlugins())
  }).then(() => {
    if (epoch !== runEpoch) return
    useWorkbenchStore.getState().setPluginsReady(true)
  }).catch((error: unknown) => {
    if (epoch !== runEpoch) return
    appPluginRuntime.host.diagnostics.push({
      code: 'app/plugin-load-failed',
      severity: 'error',
      message: asApiError(error).message,
    })
  })

  // 3. Reactive store subscriptions replacing 15 React useEffects.
  let prevWorkspace = sb.activeWorkspaceId
  let prevRoute = `${wb.center.activeGroupId}:${wb.center.active}`
  let prevScopeKey = ''
  let prevPruneKey: string | null = null
  let ensureScheduled = false

  const scheduleEnsureSymbols = () => {
    if (ensureScheduled) return
    ensureScheduled = true
    queueMicrotask(() => {
      ensureScheduled = false
      if (epoch !== runEpoch) return
      const curSb = useSymbolBrowserStore.getState()
      if (!curSb.configReady || !curSb.compLibrariesReady) return
      void domainEngines.browser.pages.ensure(curSb.currentSymbolQuery())
    })
  }

  const syncViewAndQuery = () => {
    const curWb = useWorkbenchStore.getState()
    const curSb = useSymbolBrowserStore.getState()
    const ws = curSb.activeWorkspaceId
    const route = `${curWb.center.activeGroupId}:${curWb.center.active}`
    const scopeKey = `${ws}:${route}`

    editCoordinator.setView(ws, route)
    if (scopeKey !== prevScopeKey) {
      prevScopeKey = scopeKey
      editingRuntime.setScopeKey(scopeKey)
    }

    if (ws !== prevWorkspace) {
      prevWorkspace = ws
      browser.setQuery({ component_library_id: ws }, { silent: true })
      editCoordinator.mark('query')
      void curSb.loadIssues()
    } else if (route !== prevRoute) {
      prevRoute = route
      editCoordinator.mark('query')
    }

    // Sync plugin workspace scope
    const snap = curSb.browserSnap
    appPluginRuntime.setScope({
      workspaceId: ws || null,
      selectedSymbolId: snap.selected?.id ?? null,
      libraryFilterId: snap.query.library || null,
    })

    // Defer ensure to a microtask so callers that synchronously pair setQuery + refresh
    // (showAll, selectLibrary, Toolbar search) do not trigger a redundant GET first.
    if (curSb.configReady && curSb.compLibrariesReady) {
      const q = curSb.currentSymbolQuery()
      if (domainEngines.browser.pages.getSnapshot().key !== JSON.stringify(q)) {
        scheduleEnsureSymbols()
      }
    }

    // Prune stale plugin views once hydrated and plugins ready
    if (curWb.hydrated && curWb.pluginsReady) {
      const sidebar = curWb.layout.primarySidebar.activeViewId
      if (sidebar !== WORKBENCH_WORKSPACE_VIEW && !appPluginRuntime.host.entries('sidebar.panel').some(entry => (entry.options?.id || entry.id) === sidebar)) {
        curWb.setPrimaryActiveView(WORKBENCH_WORKSPACE_VIEW)
      }
      const viewIds = appPluginRuntime.host.entries('app.view').map((entry) => entry.options.id)
      const pruneKey = JSON.stringify(viewIds)
      if (pruneKey !== prevPruneKey) {
        prevPruneKey = pruneKey
        curWb.pruneViews(viewIds)
      }
    }

    // Recover running/terminal backend tasks when bottom panel opens
    if (curWb.pluginsReady && curWb.layout.bottomPanel.visible) {
      const pluginIds = appPluginRuntime.loader.getSnapshot()
        .filter((plugin) => plugin.enabled)
        .map((plugin) => plugin.id)
      void recoverTasks(pluginIds)
    }
  }

  const unsubWb = useWorkbenchStore.subscribe(syncViewAndQuery)
  const unsubSb = useSymbolBrowserStore.subscribe(syncViewAndQuery)
  const unsubSidebar = appPluginRuntime.host.subscribe('sidebar.panel', syncViewAndQuery)
  const unsubHost = appPluginRuntime.host.subscribe('app.view', syncViewAndQuery)

  // 布局快捷键只在非输入控件里生效，且不拦截 Shift 组合。
  const onKeyDown = (event: KeyboardEvent) => {
    if (!(event.ctrlKey || event.metaKey) || event.shiftKey) return
    const target = event.target
    if (target instanceof Element
      && target.closest('input, textarea, select, [contenteditable="true"]')) return
    const key = event.key.toLowerCase()
    if (event.altKey) {
      if (key !== 'b') return
      event.preventDefault()
      wb.toggleAuxiliarySidebar()
      return
    }
    if (key === 'b') {
      event.preventDefault()
      wb.togglePrimarySidebar()
    } else if (key === 'j') {
      event.preventDefault()
      wb.toggleBottomPanel()
    }
  }
  window.addEventListener('keydown', onKeyDown)

  // 4. Start SSE events, data watcher, and SSE-aware desktop heartbeat session.
  const stopEvents = desktopEvents.start()
  const stopWatch = watchDesktopData({
    canRead: matchingRefresh.canRead,
    readStatus: () => useSymbolBrowserStore.getState().loadStatusTracked(),
    refreshLibraries: () => useSymbolBrowserStore.getState().loadLibraries(),
    syncData(version) {
      const curSb = useSymbolBrowserStore.getState()
      const current = browser.pages.getSnapshot()
      if (!curSb.configReady || !curSb.compLibrariesReady || current.loading
          || editCoordinator.getSnapshot()?.status === 'refreshing') return false
      const visible = current.version
      if (!visible || visible.instance_id !== version.instance_id || visible.data_revision < version.data_revision) {
        void curSb.refreshSymbols()
        void curSb.loadIssues()
      }
      return true
    },
  })
  const detachWatch = matchingRefresh.attachWatch(stopWatch)

  const session = startDesktopSession({
    fetchFn: fetch,
    setTimer: setTimeout,
    clearTimer: clearTimeout,
    events: desktopEvents,
    fallbackIntervalMs: 1000,
    statusUrl: '/api/status',
    issueStatusToken: () => useSymbolBrowserStore.getState().beginHeartbeatStatus(),
    onStatus: (event) => useSymbolBrowserStore.getState().publishHeartbeatStatus(event),
  })

  // 5. Initial single-shot bootstrap fetches (no duplicate loadSettings/loadCompLibraries).
  syncViewAndQuery()
  void sb.loadConfig()
  void sb.loadCompLibraries()
  void sb.loadLibraries()
  void sb.loadIssues()
  void sb.loadStatusTracked()
  void sb.reloadCompTypes()
  void sb.refreshEditHistory()

  const stop = () => {
    if (activeCleanup !== stop) return
    activeCleanup = null
    runEpoch += 1
    unsubWb()
    unsubSb()
    unsubHost()
    unsubSidebar()
    window.removeEventListener('keydown', onKeyDown)
    detachWatch()
    stopWatch()
    session.stop()
    stopEvents()
    uninstallEditing()
    editingRuntime.setObjectProvider(null)
    editingRuntime.setOnError(null)
    editingRuntime.setOnResult(null)
    setLoadingCallback(null)
    useSymbolBrowserStore.getState().deactivateRuntime()
    useWorkbenchStore.getState().resetWorkbench()
    useDialogStore.getState().resetDialogs()
  }

  activeCleanup = stop
  return stop
}

export function stopAppRuntime(): void {
  activeCleanup?.()
}
