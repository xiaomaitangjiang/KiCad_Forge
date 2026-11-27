import { useState, useEffect, useCallback, useMemo, useRef, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { setLoadingCallback, api } from './api'
import { useToast } from './hooks/useToast'
import { useDarkMode } from './hooks/useDarkMode'
import { useStatus, useLibraries, usePlugins, useIssues, useMatches, useSettings, useComponentLibraries } from './hooks/useData'
import { useComponentTypes } from './hooks/useComponentTypes'
import TopBar from './components/TopBar'
import Workbench from './workbench/Workbench'
import { useWorkbenchLayout } from './workbench/useWorkbenchLayout'
import {
  useCenterNavigation, serializeCenterState, CENTER_HOME, CENTER_SETTINGS, CENTER_TYPES, CENTER_MATCHING,
} from './workbench/useCenterNavigation'
import { OverlayProvider, useOverlayDepth } from './workbench/overlay'
import CenterGroups from './workbench/CenterGroups'
import Toolbar from './components/Toolbar'
import PasteTargetDialog from './components/PasteTargetDialog'
import SymbolTable from './components/SymbolTable'
import Inspector from './components/Inspector'
import { SettingsModal, PluginsModal, TypeModal, CreateLibraryModal, ImportingModal, ClassifyResultModal, MatchSuggestModal, DeleteLibraryModal, ConfirmDialog } from './components/Modals'
import TypeMatchingModal from './components/TypeMatchingModal'
import DuplicateScanModal from './components/DuplicateScanModal'
import { committedRefreshOutcome, isMatchingReport } from './lib/typeMatching'
import { nextEditRefreshAttempt, planEditRefreshRetry, runEditRefreshFlow } from './lib/editRefresh'
import { createSymbolRefresher, switchWorkspaceQuery, selectAllQuery } from './lib/symbolRefresh'
import { createSymbolPageModel, symbolQuery } from './models/symbol-pages'
import { readDataVersion, receiptHostChanged, startDesktopSession, statusConfirmsReceipt } from './lib/desktopSession'
import { desktopEvents, watchDesktopData } from './lib/desktopEvents'
import { formatNumber, formatStatusCount } from './lib/format'
import { typeLabelOf } from './lib/typeMetadata'
import { appPluginRuntime } from './plugin-host/app-host'
import Icon from './ui/Icon'
import { editingRuntime } from './editing/runtime'
import { isUncertainWriteError } from './editing/command-service'
import { reasonLabel } from './editing/reasons'
import { ClipboardError, buildEnvelope, copyEnvelope, parseEnvelope, readClipboardText } from './editing/clipboard-model'
import { cutSignature, envelopeMatchesCut, moveDirectItems } from './editing/move-model'
import {
  clearSelection, emptySelection, normalizeSelection,
  removeFromSelection, selectAllIn, selectOnly, toggleSelection,
} from './editing/selection-model'
import { MAX_CLIPBOARD_ITEMS } from './editing/limits'
import { taskOverview } from './plugin-host/task-overview'
import { recoverTasks } from './plugin-host/task-recovery'
import { usePluginEntries } from './components/PluginSlot'
import { PluginEntry } from './plugin-host/slot-host'
import './App.css'
import './ui/controls.css'
import './plugin-slots.css'

const API = '/api'

// 浮层（菜单/弹窗）存在时 Escape 归栈顶；没有浮层才清除待剪切标记（ED-005/044）。
function EscapeCutClearer({ active, onClear }) {
  const depth = useOverlayDepth()
  const activeRef = useRef(active)
  const depthRef = useRef(depth)
  const onClearRef = useRef(onClear)
  activeRef.current = active
  depthRef.current = depth
  onClearRef.current = onClear
  useEffect(() => {
    const handler = (event) => {
      if (event.key !== 'Escape' || event.defaultPrevented || event.isComposing || event.keyCode === 229) return
      if (depthRef.current > 0 || !activeRef.current) return
      onClearRef.current?.()
    }
    document.addEventListener('keydown', handler)
    return () => document.removeEventListener('keydown', handler)
  }, [])
  return null
}

export default function App() {
  const { t, i18n } = useTranslation()
  const { toast, toastMsg } = useToast()
  const { dark, toggleDark } = useDarkMode()

  // Data hooks
  const { status, loadStatus, loadStatusTracked, beginHeartbeatStatus, publishHeartbeatStatus } = useStatus()
  // 心跳回调放进 ref：即使 useStatus 因模型重建换了函数身份，也不重启心跳会话。
  const heartbeatCallbacksRef = useRef(null)
  heartbeatCallbacksRef.current = { beginHeartbeatStatus, publishHeartbeatStatus }
  // 全库统计与当前筛选结果分开：只有完整合法计数才显示数字，未知用 …，过期保留旧数字并说明。
  const libraryStatsKnown = status.known === true
  const formattedSymbolTotal = formatStatusCount(status, 'symbols', i18n.language)
  const formattedFootprintTotal = formatStatusCount(status, 'footprints', i18n.language)
  const libraryStatsText = t('toolbar.symbolsFootprints', {
    symbols: formattedSymbolTotal,
    footprints: formattedFootprintTotal,
  })
  const libraryTotalsText = t('status.libraryTotals', {
    symbols: formattedSymbolTotal,
    footprints: formattedFootprintTotal,
  })
  const libraryStatsNotice = !libraryStatsKnown
    ? t('app.loadingSymbols')
    : (status.stale
      ? (status.reason === 'error' && status.error
        ? t('status.loadFailed', { error: status.error })
        : t('lcsc.refreshReason.status'))
      : '')
  const [symbolPages] = useState(() => createSymbolPageModel({
    read: api.symbolPage, verify: api.verifySymbolSelection,
  }))
  const symbolPage = useSyncExternalStore(symbolPages.subscribe, symbolPages.getSnapshot, symbolPages.getSnapshot)
  const symbols = useMemo(() => [...symbolPage.pages.values()].flat(), [symbolPage.pages])
  const symbolsError = symbolPage.error
  const symbolsLoading = symbolPage.loading || (symbolPage.total === null && !symbolsError)
  const resultTotal = symbolPage.total ?? 0
  const workspaceTotal = symbolPage.facets?.workspace_total ?? resultTotal
  useEffect(() => symbolPages.invalidate, [symbolPages])
  const { libraries, librariesError, loadLibraries, loadLibrariesTracked } = useLibraries()
  const { plugins, loadPlugins } = usePlugins()
  const { issues, loadIssues } = useIssues()
  const { matches, loadMatches } = useMatches()
  const { settings, setSettings, loadSettings, configReady } = useSettings()
  const { compLibraries, compLibrariesReady, loadCompLibraries } = useComponentLibraries()
  // 元件类型表：启动即加载，全应用共用一份快照（Sidebar / Inspector / SymbolTable / 类型管理）
  const { types: compTypes, typeMap, loading: compTypesLoading, error: compTypesError,
          stale: compTypesStale, canWrite: compTypesWritable,
          reload: loadCompTypes, mutate: mutateCompType } = useComponentTypes()
  // 布局持久化只存尺寸/显隐/活动视图，业务状态仍留在 App。
  const workbench = useWorkbenchLayout(settings, configReady)
  const layoutRecoveryNotified = useRef(false)

  // 损坏的布局快照已经按默认布局渲染；只提示一次，不把它当成业务数据写回。
  useEffect(() => {
    if (!workbench.recovered || layoutRecoveryNotified.current) return
    layoutRecoveryNotified.current = true
    toastMsg(t('workbench.layoutRecovered'))
  }, [workbench.recovered, toastMsg, t])

  // 提交后刷新的归属（N1）：用户查询/筛选/工作区/中心页每变一次就推进意图
  // 代次。刷新流程冻结发起时的代次，只有仍是最新意图时才允许发布列表、改
  // 查询/筛选、选中对象或清通知。noticeEpoch 单独记录“用户关闭通知”。
  const editRefreshIntentRef = useRef({
    intentEpoch: 0, workspaceId: '', route: '', noticeEpoch: 0, selectionEpoch: 0,
  })
  const suppressEditIntentRef = useRef(false)
  const markEditIntent = useCallback(() => {
    if (!suppressEditIntentRef.current) editRefreshIntentRef.current.intentEpoch += 1
  }, [])
  const markSelectionIntent = useCallback(() => {
    if (!suppressEditIntentRef.current) editRefreshIntentRef.current.selectionEpoch += 1
  }, [])

  // UI state
  const [filter, setFilterState] = useState('')
  const [search, setSearchState] = useState('')
  // 对象列表选择（ED-020..024）：只存 UUID；集合与详情对象分开。
  const [selection, setSelection] = useState(emptySelection)
  const anchorRef = useRef(null)
  const rangeReadRef = useRef(null)
  const selectStateRef = useRef(selection)
  selectStateRef.current = selection
  const clearSymbolSelection = useCallback(() => {
    markSelectionIntent()
    rangeReadRef.current?.abort()
    anchorRef.current = null
    setSelection(clearSelection())
  }, [markSelectionIntent])
  const [targetLib, setTargetLibState] = useState('')
  const [issueFilter, setIssueFilterState] = useState(false)
  // 对象粘贴/移动的目标与冲突确认（ED-031/032、ED-042）；粘贴只在前端持有
  // 待提交的剪贴板内容，移动只持有宿主 token 与直接项身份。
  const [pasteIntent, setPasteIntent] = useState(null)
  const pasteOriginRef = useRef(null)
  // 待移动意图（ED-040/044）：宿主 token + 直接项身份，源对象在移动提交前不动。
  const [pendingCut, setPendingCut] = useState(null)
  const [editHistory, setEditHistory] = useState({ canUndo: false, canRedo: false, undo: null, redo: null, entries: [] })
  // 提交后刷新结果（R6）：只有全部必要读取都发布并真正定位到对象才算成功；
  // 失败时保留旧数据与旧查询，只允许“重试读取”，绝不重发写请求。
  const [editRefresh, setEditRefresh] = useState(null)
  const [scrollRequest, setScrollRequest] = useState(null)
  const scrollSeqRef = useRef(0)
  // 通知的归属以 ref 为准：所有写入都经过 editRefreshPresenter，渲染时不再
  // 用 state 回写 ref，避免异步流程刚设的 attempt 被一次旧渲染覆盖。
  const editRefreshRef = useRef(null)
  // 刷新编号只用于归属，与当前通知是否存在无关：清通知/失败/成功都不能让
  // 编号回退，否则在途的旧刷新会与后来者复用同一个编号。
  const editRefreshAttemptRef = useRef(0)

  // 查询状态（关键词 + 目标库）同时放在 state（渲染）和 ref（刷新读取）里。
  // 两个 setter 是唯一入口：改 UI 的同时同步 ref —— 只在 useEffect 里补 ref
  // 会漏掉“等待期间用户改了查询”的情况。
  const queryRef = useRef({ search: '', targetLib: '', workspace: '', filter: '', issueOnly: false })
  const setSearch = useCallback((value) => {
    markEditIntent()
    if (!suppressEditIntentRef.current && queryRef.current.search !== value) clearSymbolSelection()
    queryRef.current.search = value
    setSearchState(value)
  }, [markEditIntent, clearSymbolSelection])
  const setTargetLib = useCallback((value) => {
    markEditIntent()
    if (!suppressEditIntentRef.current && queryRef.current.targetLib !== value) clearSymbolSelection()
    queryRef.current.targetLib = value
    setTargetLibState(value)
  }, [markEditIntent, clearSymbolSelection])
  const setFilter = useCallback((value) => {
    markEditIntent()
    if (!suppressEditIntentRef.current && queryRef.current.filter !== value) clearSymbolSelection()
    queryRef.current.filter = value
    setFilterState(value)
  }, [markEditIntent, clearSymbolSelection])
  const setIssueFilter = useCallback((value) => {
    markEditIntent()
    const next = typeof value === 'function' ? value(queryRef.current.issueOnly) : value
    if (!suppressEditIntentRef.current && queryRef.current.issueOnly !== next) clearSymbolSelection()
    queryRef.current.issueOnly = next
    setIssueFilterState(next)
  }, [markEditIntent, clearSymbolSelection])

  const currentSymbolQuery = useCallback((q = queryRef.current.search, lib = queryRef.current.targetLib) => symbolQuery({
    q, library: lib, component_library_id: queryRef.current.workspace,
    type_id: queryRef.current.filter, issue_only: queryRef.current.issueOnly,
  }), [])
  const loadSymbolsTracked = useCallback((q, lib) => symbolPages.refresh(currentSymbolQuery(q, lib)),
    [currentSymbolQuery, symbolPages])
  const loadSymbols = useCallback(async (q, lib) => {
    const result = await loadSymbolsTracked(q, lib)
    return result.status === 'published' ? result.data : null
  }, [loadSymbolsTracked])
  // ---- Unified query state: keyword + library travel together ----
  // 稳定的刷新回调：调用时才从 ref 取最新查询，所有“操作完成后刷新”都用它。
  const refreshSymbols = useMemo(
    () => createSymbolRefresher(loadSymbols, () => queryRef.current),
    [loadSymbols])

  const matchingRefreshRef = useRef(null)
  const matchingWriteRef = useRef(false)
  const matchingWatchRef = useRef(null)
  const statusRef = useRef(status)
  statusRef.current = status

  const refreshMatchingViews = useCallback(async (report, previous, restart = false) => {
    const key = JSON.stringify(currentSymbolQuery())
    const discarded = { status: 'superseded', discarded: true, details: [] }
    if (previous && (matchingRefreshRef.current?.key !== key
      || matchingRefreshRef.current.report !== report)) return discarded
    const run = { key, report }
    matchingRefreshRef.current = run
    const current = () => matchingRefreshRef.current === run && JSON.stringify(currentSymbolQuery()) === key
    const receipt = readDataVersion(report)
    const knownHostAtStart = statusRef.current.version?.instance_id
    const jobs = {
      symbols: loadSymbolsTracked,
      libraries: loadLibrariesTracked,
      status: async () => {
        if (statusConfirmsReceipt(statusRef.current, receipt)) return { status: 'published' }
        const result = await loadStatusTracked()
        if (result.status !== 'published' || !receipt) return result
        const version = result.version
        if (version?.instance_id === receipt.instance_id && version.data_revision >= receipt.data_revision)
          return result
        if (version?.instance_id && version.instance_id !== receipt.instance_id) {
          // With no previous refresh, both sources were read after this host was observed.
          if ((!previous || restart) && knownHostAtStart === version.instance_id) return result
          const symbols = await loadSymbolsTracked()
          if (symbols.status !== 'published') return symbols
          return loadLibrariesTracked()
        }
        return { status: 'failed', reason: 'busy' }
      },
    }
    const pending = !restart && previous?.details
      ? previous.details.filter(item => item.status !== 'published').map(item => item.source.split('.').at(-1))
      : Object.keys(jobs)
    const results = []
    const sources = []
    for (const name of pending) {
      if (!current()) return discarded
      if (!jobs[name]) continue
      sources.push(`classifying.sources.${name}`)
      try {
        let outcome = await jobs[name]()
        for (const delay of [80, 180]) {
          if (outcome?.reason !== 'busy' && outcome?.error?.status !== 503) break
          await new Promise(resolve => setTimeout(resolve, delay))
          if (!current()) return discarded
          outcome = await jobs[name]()
        }
        results.push({ status: 'fulfilled', value: outcome })
      } catch (reason) { results.push({ status: 'rejected', reason }) }
    }
    if (!current()) return discarded
    const result = committedRefreshOutcome(results, sources)
    if (result.status === 'published') run.confirmed = receipt
    return result
  }, [currentSymbolQuery, loadSymbolsTracked, loadStatusTracked, loadLibrariesTracked])

  const [loading, setLoading] = useState(false)
  const [pluginsReady, setPluginsReady] = useState(false)
  const center = useCenterNavigation()
  const sidebarActivities = usePluginEntries('sidebar.panel')
  // 仅第三方插件仍使用 app.view 中心页（WP-009）；内置 LCSC/Git 已迁到侧栏。
  const viewEntries = usePluginEntries('app.view')
  const taskSnapshot = useSyncExternalStore(taskOverview.subscribe, taskOverview.getSnapshot, taskOverview.getSnapshot)
  const pruneCenter = center.prune

  // 内置插件（LCSC/Git）只出现在左侧活动栏与主侧栏，不再注册 app.view。
  // 水合与插件发现完成后按当前 app.view 贡献清理页签：历史遗留的
  // view:git-details / view:lcsc-details 被移除，第三方插件页保持可用，
  // 不重置用户其余分组布局。
  useEffect(() => {
    if (!center.hydrated || !pluginsReady) return
    pruneCenter(viewEntries.map((entry) => entry.options.id))
  }, [center.hydrated, pluginsReady, pruneCenter, viewEntries])

  // 第三方插件视图入口：从侧栏列表打开对应中心页。
  const openPluginView = useCallback((localId) => {
    const entry = viewEntries.find((item) => item.contribution?.localId === localId)
    if (entry) center.selectView(entry.options.id)
  }, [viewEntries, center])

  // 中心分组的水合/持久化：先等宿主布局就绪，再用同一份 v2 快照替换默认树。
  // 首次水合只记录基线，不把默认树写回，避免启动时覆盖用户已保存的分组。
  const centerSnapshot = useMemo(() => serializeCenterState(center), [center])
  const centerSnapshotRef = useRef(null)
  const hydrateCenter = center.hydrate
  const setCenterState = workbench.setCenterState
  useEffect(() => {
    if (!workbench.hydrated || center.hydrated) return
    hydrateCenter(workbench.layout.center)
  }, [workbench.hydrated, workbench.layout.center, center.hydrated, hydrateCenter])
  useEffect(() => {
    if (!center.hydrated) return
    if (centerSnapshotRef.current === null) {
      centerSnapshotRef.current = centerSnapshot
      return
    }
    if (centerSnapshotRef.current === centerSnapshot) return
    centerSnapshotRef.current = centerSnapshot
    setCenterState(center)
  }, [center.hydrated, centerSnapshot, setCenterState, center])

  // Modal visibility（设置/类型已迁到中心页，不再占独立弹窗）
  const [showPlugins, setShowPlugins] = useState(false)
  const [pendingDeleteLib, setPendingDeleteLib] = useState(null)  // DeleteLibraryModal pending

  // 确认弹窗（替代 window.confirm）：复用统一 Modal，进入浮层栈并做焦点恢复。
  const [confirmState, setConfirmState] = useState({
    open: false, message: '', title: '', confirmLabel: '', danger: true,
  })
  const confirmResolve = useRef(null)

  const showConfirm = useCallback((message, options = {}) => {
    return new Promise((resolve) => {
      confirmResolve.current = resolve
      setConfirmState({
        open: true,
        message,
        title: options.title || '',
        confirmLabel: options.confirmLabel || '',
        danger: options.danger !== false,
      })
    })
  }, [])

  // Two-step delete — the request carries the object kind so the right API is
  // used: 'symbol' → /api/libraries (unregister; file removal is opt-in),
  // 'component' → /api/component-libraries (registration only, never files).
  const confirmDeleteLib = useCallback(async (deleteFile) => {
    const req = pendingDeleteLib
    if (!req) return
    setPendingDeleteLib(null)
    const { kind, lib } = req
    // 只有被删的正好是当前选中的库才清目标库：关键词始终保留，
    // 删别的库不该把用户的查询一起清掉。
    const dropTarget = () => { if (queryRef.current.targetLib === lib.id) setTargetLib('') }
    if (kind === 'symbol') {
      const r = await api.deleteLibrary(lib.id, deleteFile)
      if (r?.ok) {
        toastMsg(deleteFile
          ? t('toast.deleted', { name: lib.name, extra: r.deleted_file ? ' (+file)' : '' })
          : t('toast.removed', { name: lib.name }))
        loadLibraries(); dropTarget(); refreshSymbols()
      } else toastMsg(r?.error || t('toast.failedUnknown'))
    } else {
      const r = await api.saveCompLibrary({ action: 'remove', id: lib.id })
      if (r?.ok) {
        toastMsg(t('toast.removed', { name: lib.name }))
        loadLibraries(); dropTarget(); refreshSymbols()
      } else toastMsg(r?.error || t('toast.failedUnknown'))
    }
  }, [pendingDeleteLib, t, toastMsg, loadLibraries, refreshSymbols, setTargetLib])

  const handleConfirmYes = useCallback(() => {
    confirmResolve.current?.(true)
    confirmResolve.current = null
    setConfirmState({ open: false, message: '', title: '', confirmLabel: '', danger: true })
  }, [])

  const handleConfirmNo = useCallback(() => {
    confirmResolve.current?.(false)
    confirmResolve.current = null
    setConfirmState({ open: false, message: '', title: '', confirmLabel: '', danger: true })
  }, [])

  // Loading callback
  useEffect(() => { setLoadingCallback(setLoading) }, [])

  // Workspace bootstrap: config (active workspace) + component library list
  // load once on mount — both hooks are lazy otherwise (SettingsModal-only)
  useEffect(() => { loadSettings(); loadCompLibraries() }, []) // eslint-disable-line react-hooks/exhaustive-deps

  // Active workspace — three distinct states:
  //   undefined → never chosen: default to the first workspace
  //   ''        → the user explicitly picked "All workspaces"
  //   <id>      → a concrete workspace (falls back if it was deleted)
  const activeLib = useMemo(() => {
    const configured = settings.active_component_library
    if (configured === undefined) return compLibraries[0]?.id || ''
    if (configured === '') return ''
    return compLibraries.some(c => c.id === configured) ? configured : (compLibraries[0]?.id || '')
  }, [settings.active_component_library, compLibraries])

  // 刷新归属里要比较的实时上下文。工作区/中心页变化由下面的 effect 推进代次；
  // 渲染时同步 ref，网络回调即使赶在 effect 前也能看到最新值。
  editRefreshIntentRef.current.workspaceId = activeLib
  editRefreshIntentRef.current.route = `${center.activeGroupId}:${center.active}`
  queryRef.current.workspace = activeLib
  useEffect(() => {
    markEditIntent()
  }, [activeLib, center.activeGroupId, center.active, markEditIntent])

  useEffect(() => {
    if (configReady && compLibrariesReady) void symbolPages.ensure(currentSymbolQuery())
  }, [activeLib, configReady, compLibrariesReady, currentSymbolQuery, filter, issueFilter, search, symbolPages, targetLib])

  const displayedQueryKey = JSON.stringify(currentSymbolQuery())
  const shown = symbolPage.key === displayedQueryKey
  const allLoaded = resultTotal > 0 && resultTotal <= MAX_CLIPBOARD_ITEMS
    && symbolPage.pages.get(0)?.length === resultTotal
  const byId = useMemo(() => new Map(symbols.map(row => [row.id, row])), [symbols])
  const [verifiedSelection, setVerifiedSelection] = useState(null)
  const verifyEpoch = useRef({ key: null, epoch: 0 })
  const hasOffPageSelection = selection.ids.some(id => !byId.has(id))
  useEffect(() => {
    if (!shown || symbolPage.total === null || symbolPage.loading) return undefined
    const previous = verifyEpoch.current
    const changed = previous.key === symbolPage.key && previous.epoch !== symbolPage.snapshotEpoch
    verifyEpoch.current = { key: symbolPage.key, epoch: symbolPage.snapshotEpoch }
    if (selection.ids.length === 0 || (!changed && !hasOffPageSelection &&
        anchorRef.current?.epoch === symbolPage.snapshotEpoch)) return undefined
    const controller = new AbortController()
    const intent = editRefreshIntentRef.current.selectionEpoch
    symbolPages.verifySelection(selection.ids, selection.anchorId, controller.signal).then(result => {
      if (controller.signal.aborted || intent !== editRefreshIntentRef.current.selectionEpoch) return
      anchorRef.current = result.anchorIndex === null ? null
        : { id: selection.anchorId, index: result.anchorIndex, epoch: symbolPage.snapshotEpoch }
      setVerifiedSelection({ epoch: symbolPage.snapshotEpoch, ...result })
      setSelection(current => current === selection ? normalizeSelection(current, result.matched) : current)
    }).catch(() => {
      if (!controller.signal.aborted && intent === editRefreshIntentRef.current.selectionEpoch)
        toastMsg(t('topbar.selectionReadFailed'))
    })
    return () => controller.abort()
  }, [hasOffPageSelection, selection, shown, symbolPage.key, symbolPage.loading,
    symbolPage.snapshotEpoch, symbolPage.total, symbolPages, t, toastMsg])

  const cachedSelected = byId.get(selection.activeId)
  const [readSelected, setReadSelected] = useState(null)
  useEffect(() => {
    if (!shown || cachedSelected || !selection.activeId) return undefined
    let active = true
    api.symbol(selection.activeId).then(row => {
      if (active) setReadSelected({ row, epoch: symbolPage.snapshotEpoch })
    }).catch(() => {})
    return () => { active = false }
  }, [cachedSelected, selection.activeId, shown, symbolPage.snapshotEpoch])
  const selected = cachedSelected ?? (readSelected?.row?.id === selection.activeId
    && readSelected.epoch === symbolPage.snapshotEpoch ? readSelected.row : null)

  // 粘贴/移动目标是已登记的符号库（/api/libraries），不是元件库包。
  // 只列出当前工作空间的库；无工作空间（"全部"）时退回全部已登记库。
  const pasteTargets = useMemo(() => {
    if (!activeLib) return libraries
    return libraries.filter(lib => lib.component_library_id === activeLib)
  }, [libraries, activeLib])

  const selectSymbol = useCallback((symbol, options = {}) => {
    if (!shown || !symbol?.id) return
    markSelectionIntent()
    rangeReadRef.current?.abort()
    const mode = options.mode || 'single'
    if (mode !== 'range') {
      anchorRef.current = { id: symbol.id, index: options.index, epoch: symbolPage.snapshotEpoch }
      setSelection(current => mode === 'toggle' ? toggleSelection(current, symbol.id) : selectOnly(symbol.id))
      return
    }
    const current = selectStateRef.current
    const anchorId = current.anchorId || current.activeId
    if (!anchorId) {
      anchorRef.current = { id: symbol.id, index: options.index, epoch: symbolPage.snapshotEpoch }
      setSelection(selectOnly(symbol.id))
      return
    }
    const controller = new AbortController()
    rangeReadRef.current = controller
    const intent = editRefreshIntentRef.current.selectionEpoch
    const currentIntent = () => !controller.signal.aborted
      && intent === editRefreshIntentRef.current.selectionEpoch
    void (async () => {
      const anchor = anchorRef.current
      const index = anchor?.id === anchorId && anchor.epoch === symbolPage.snapshotEpoch
        ? anchor.index : (await symbolPages.verifySelection([], anchorId, controller.signal)).anchorIndex
      if (!currentIntent()) return
      if (!Number.isInteger(index) || !Number.isInteger(options.index)) throw new Error('Missing range anchor')
      const ids = await symbolPages.readRange(Math.min(index, options.index),
        Math.max(index, options.index), controller.signal)
      if (currentIntent()) setSelection({ ids, activeId: symbol.id, anchorId })
    })().catch(() => { if (currentIntent()) toastMsg(t('topbar.selectionReadFailed')) })
  }, [markSelectionIntent, shown, symbolPage.snapshotEpoch, symbolPages, t, toastMsg])
  const selectAllLoaded = useCallback(() => {
    if (!shown || !allLoaded) return
    markSelectionIntent()
    rangeReadRef.current?.abort()
    setSelection(selectAllIn(symbolPage.pages.get(0).map(row => row.id)))
  }, [allLoaded, markSelectionIntent, shown, symbolPage.pages])

  // 工具栏「剪切」是否显示为可用：只按已加载对象与库锁判断；真正授权在宿主，
  // 这里不能把只读源库显示成可写（ED-013/030）。
  const selectionWritable = useMemo(() => {
    if (!shown || selection.ids.length === 0) return false
    return selection.ids.every((id) => {
      const row = byId.get(id)
      if (row) return row.locked !== true
      return verifiedSelection?.epoch === symbolPage.snapshotEpoch
        && verifiedSelection.matched.has(id) && !verifiedSelection.locked.has(id)
    })
  }, [byId, selection.ids, shown, symbolPage.snapshotEpoch, verifiedSelection])

  // 对象菜单/快捷键的统一结果提示（ED-006）：不可用给原因，失败按类型区分，
  // 成功与 noop 不打扰用户。
  const reportEditingResult = useCallback((result) => {
    if (!result || result.status === 'noop') return
    if (result.status === 'done') {
      if (result.operation === 'copy') toastMsg(t('topbar.copiedSymbols', { count: result.count ?? 0 }))
      return
    }
    if (result.status === 'stale') { toastMsg(t('topbar.editStaleTarget')); return }
    if (result.status === 'disabled') {
      const label = reasonLabel(result.reason, t)
      if (label) toastMsg(label)
      return
    }
    if (result.status !== 'failed') return
    const code = result.error?.code
    if (code === 'clipboardUnavailable') { toastMsg(t('topbar.clipboardUnavailable')); return }
    if (code === 'clipboardDenied') { toastMsg(t('topbar.clipboardDenied', { error: result.error?.message || '' })); return }
    if (code === 'aborted') { toastMsg(t(result.command === 'cut' ? 'topbar.cutAborted' : 'topbar.pasteAborted')); return }
    if (code === 'clipboardTooLarge') { toastMsg(t('topbar.clipboardTooLarge')); return }
    if (code === 'clipboardEmpty') { toastMsg(t('topbar.clipboardNoEnvelope')); return }
    if (code === 'clipboardFormat') { toastMsg(t('topbar.clipboardBadEnvelope')); return }
    if (code === 'target_not_found' || code === 'target_not_writable') { toastMsg(t('topbar.pasteNoTarget')); return }
    if (code === 'invalid_token') { toastMsg(t('topbar.cutExpired')); return }
    if (code === 'source_changed' || code === 'conflict') { toastMsg(t('topbar.sourceChanged')); return }
    if (code === 'operation_conflict') { toastMsg(t('topbar.operationConflict')); return }
    if (code === 'history_empty') { toastMsg(t('topbar.undoEmpty')); return }
    if (code === 'history_conflict') { toastMsg(t('topbar.editConflict')); return }
    toastMsg(t('topbar.editCommandFailed', { command: result.command || '' }))
  }, [t, toastMsg])

  // ---- 编辑命令运行时（ED-001/002/003）----
  // 全局只装一个 keydown 分发器；文本目标由 focusin/selectionchange 记录。
  // 对象列表上下文通过 provider 暴露给命令服务，默认不支持写入（宿主服务未接入前）。
  const editingObjectStateRef = useRef(null)
  const selectionCommandsRef = useRef({})
  const selectionRef = useRef(selection)
  selectionRef.current = selection
  const pendingCutRef = useRef(pendingCut)
  pendingCutRef.current = pendingCut
  const clearPendingCut = useCallback(() => {
    const cut = pendingCutRef.current
    pendingCutRef.current = null
    setPendingCut(null)
    if (cut?.token) api.clearCut(cut.token).catch(() => {})
    toastMsg(t('topbar.cutCleared'))
  }, [t, toastMsg])
  const refreshEditHistory = useCallback(async () => {
    try {
      const history = await api.history()
      if (!history?.ok) {
        // 读取失败保持旧快照：不能把「不知道」显示成可撤销/可重做。
        return { status: 'failed', error: history?.error || '' }
      }
      setEditHistory({
        canUndo: history.can_undo === true,
        canRedo: history.can_redo === true,
        undo: history.undo || null,
        redo: history.redo || null,
        entries: Array.isArray(history.entries) ? history.entries : [],
      })
      return { status: 'published' }
    } catch (error) {
      return { status: 'failed', error: error?.message || String(error) }
    }
  }, [])
  useEffect(() => { refreshEditHistory() }, [refreshEditHistory])
  const historyLabel = useCallback((entry) => {
    if (!entry) return ''
    const key = entry.kind === 'move' ? 'topbar.historyMove' : 'topbar.historyPaste'
    return t(key, { count: entry.count ?? 0 })
  }, [t])

  // 提交后的只读刷新（R6/N1）：runEditRefreshFlow 冻结发起时的查询、工作区、
  // 中心页与通知代次；用户随后改搜索/换库/换工作区/第二次编辑都会推进代次，
  // 旧流程只清自己的通知，不再发布旧列表或覆盖新查询。失败时保留旧数据与
  // 旧查询，重试只读；重试前重新核对当前意图，绝不重发粘贴/移动/撤销/重做。
  const readEditRefreshContext = useCallback(() => ({
    attempt: editRefreshRef.current?.attempt ?? 0,
    intentEpoch: editRefreshIntentRef.current.intentEpoch,
    workspaceId: editRefreshIntentRef.current.workspaceId,
    route: editRefreshIntentRef.current.route,
    noticeEpoch: editRefreshIntentRef.current.noticeEpoch,
    selectionEpoch: editRefreshIntentRef.current.selectionEpoch,
  }), [])
  const editRefreshPresenter = useMemo(() => ({
    pending(notice) {
      editRefreshRef.current = notice
      setEditRefresh(notice)
    },
    failed(notice) {
      editRefreshRef.current = notice
      setEditRefresh(notice)
    },
    clear(attempt) {
      // 只清自己这张卡片：另一个刷新的失败/进行中通知不能被旧流程抹掉。
      if (editRefreshRef.current?.attempt !== attempt) return
      editRefreshRef.current = null
      setEditRefresh(null)
    },
    applyQuery(targetLibraryId) {
      // 这是刷新自己的受控迁移，不是用户输入；不能推进意图代次。
      suppressEditIntentRef.current = true
      try {
        setSearch('')
        setTargetLib(targetLibraryId || '')
        setFilter('')
        setIssueFilter(false)
      } finally {
        suppressEditIntentRef.current = false
      }
    },
    select(ids, location) {
      setSelection({ ids, activeId: ids[0], anchorId: ids[0] })
      if (ids[0]) {
        const index = location?.id === ids[0] ? location.index : undefined
        setScrollRequest({ id: ids[0], index, seq: ++scrollSeqRef.current })
      }
    },
  }), [setFilter, setIssueFilter, setSearch, setTargetLib])
  const runEditRefresh = useCallback(async (request) => {
    const attempt = editRefreshAttemptRef.current = nextEditRefreshAttempt(editRefreshAttemptRef.current)
    const query = request.locate
      ? symbolQuery({ library: request.targetLibraryId, component_library_id: queryRef.current.workspace })
      : currentSymbolQuery(request.query?.search, request.query?.targetLib)
    const primaryId = request.ids[0] || ''
    return runEditRefreshFlow({
      request,
      attempt,
      readContext: readEditRefreshContext,
      getNoticeAttempt: () => editRefreshRef.current?.attempt ?? null,
      reads: {
        libraries: loadLibrariesTracked,
        status: loadStatusTracked,
        history: refreshEditHistory,
        symbols: async () => {
          try {
            const { page, commit } = await symbolPages.readLocation(query, primaryId)
            let idSet = new Set(page.items.map(row => row.id))
            if (request.ids.some(id => !idSet.has(id))) {
              const checked = await api.verifySymbolSelection({ query, ids: request.ids })
              if (checked.instance_id !== page.instance_id || checked.data_revision !== page.data_revision
                  || checked.result_signature !== page.result_signature)
                return { status: 'superseded' }
              idSet = new Set(checked.matched_ids)
            }
            const selected = request.ids.filter(id => idSet.has(id))
            const missing = request.ids.filter(id => !idSet.has(id))
            return { status: 'published', data: page.items, commit, selection: { selected, missing },
              location: { id: primaryId, index: page.located_index } }
          } catch (error) {
            return { status: 'failed', error }
          }
        },
      },
      present: editRefreshPresenter,
      toast: toastMsg,
      translate: (key, params) => tRef.current(key, params),
    })
  }, [currentSymbolQuery, editRefreshPresenter, loadLibrariesTracked, loadStatusTracked,
    readEditRefreshContext, refreshEditHistory, symbolPages, toastMsg])
  const retryEditRefresh = useCallback(() => {
    const current = editRefreshRef.current
    if (!current || current.status === 'refreshing') return
    const plan = planEditRefreshRetry(current, {
      query: { ...queryRef.current },
      context: readEditRefreshContext(),
    })
    if (!plan) return
    return runEditRefresh(plan.request)
  }, [readEditRefreshContext, runEditRefresh])
  const dismissEditRefresh = useCallback(() => {
    // 关闭即作废旧刷新：晚到的失败提示/成功 toast 不能再出现。
    editRefreshIntentRef.current.noticeEpoch += 1
    editRefreshRef.current = null
    setEditRefresh(null)
  }, [])
  const afterHistoryApply = useCallback(async (outcome) => {
    // 撤销/重做会改变文件与 DB：刷新视图是只读重取，失败不回滚成功结果。
    pendingCutRef.current = null
    setPendingCut(null)
    const ids = (Array.isArray(outcome?.restored) ? outcome.restored : [])
      .map(item => item?.uuid).filter(Boolean)
    await runEditRefresh({
      kind: outcome?.kind || 'history',
      ids,
      query: { ...queryRef.current },
      targetLibraryId: '',
      locate: false,
      requireAll: false,
      successKey: null,
    })
  }, [runEditRefresh])
  const afterHistoryApplyRef = useRef(afterHistoryApply)
  afterHistoryApplyRef.current = afterHistoryApply
  const tRef = useRef(t)
  tRef.current = t
  // undo/redo 的网络失败可能已经提交：保持写闸门，重新读取历史快照后才解除。
  const editReconcileRef = useRef(null)
  const reconcileEditWrite = useCallback(async () => {
    if (editReconcileRef.current) return editReconcileRef.current
    const task = (async () => {
      const query = { ...queryRef.current }
      const results = await Promise.allSettled([
        refreshEditHistory(),
        loadLibrariesTracked(),
        loadSymbolsTracked(query.search, query.targetLib),
      ])
      const history = results[0]
      if (history.status === 'fulfilled' && history.value?.status === 'published') {
        editingRuntime.clearWriteUncertain()
        toastMsg(tRef.current('topbar.editUnknownRecovered'))
        return true
      }
      toastMsg(tRef.current('topbar.editUnknown'))
      return false
    })().finally(() => { editReconcileRef.current = null })
    editReconcileRef.current = task
    return task
  }, [refreshEditHistory, loadLibrariesTracked, loadSymbolsTracked, toastMsg])
  const reconcileEditWriteRef = useRef(reconcileEditWrite)
  reconcileEditWriteRef.current = reconcileEditWrite
  // 删除/分类等宿主写入与编辑命令共用同一个冻结闸门（R7）：不在写进行中
  // 接受另一端发起的写，也不让未知结果悄悄放开下一次编辑。
  const appObjectWriteRef = useRef(false)
  const beginAppObjectWrite = useCallback(() => {
    if (appObjectWriteRef.current || editingRuntime.isWriteBusy()) {
      toastMsg(tRef.current('topbar.editBusy'))
      return false
    }
    if (editingRuntime.isWriteUncertain()) {
      toastMsg(tRef.current('topbar.editUnknown'))
      void reconcileEditWriteRef.current?.()
      return false
    }
    appObjectWriteRef.current = true
    editingRuntime.setExternalBusy(true)
    return true
  }, [toastMsg])
  const endAppObjectWrite = useCallback(() => {
    appObjectWriteRef.current = false
    editingRuntime.setExternalBusy(false)
  }, [])
  const beginMatchingWrite = useCallback(() => {
    if (!beginAppObjectWrite()) return false
    matchingWriteRef.current = true
    matchingRefreshRef.current = null
    matchingWatchRef.current?.pause()
    return true
  }, [beginAppObjectWrite])
  const endMatchingWrite = useCallback(() => {
    matchingWriteRef.current = false
    endAppObjectWrite()
    matchingWatchRef.current?.resume(matchingRefreshRef.current?.confirmed)
  }, [endAppObjectWrite])
  selectionCommandsRef.current = { selectAll: selectAllLoaded }
  editingObjectStateRef.current = {
    domain: 'symbols',
    count: selection.ids.length,
    total: shown ? resultTotal : 0,
    resultsComplete: shown && allLoaded,
    // 首期对象命令只作用于首页符号列表：切到设置/类型/插件页或打开粘贴对话框后，
    // 不能让快捷键在不可见的列表背后执行命令（ED-001/002）。
    supported: center.active === CENTER_HOME && !pasteIntent,
    // 宿主会话历史（S4）：可用状态与动作标签由后端快照提供，不做前端本地栈。
    unsupported: [],
    writable: selectionWritable,
    busy: false,
    pendingCutCount: pendingCut?.ids?.length || 0,
    // 不轮询系统剪贴板（ED 资源约束）：这里只表达「可以尝试粘贴」，
    // 真正读取与格式校验发生在用户触发 execute 的边界。
    clipboard: { kind: 'unknown' },
    history: {
      undoLabel: historyLabel(editHistory.undo),
      redoLabel: historyLabel(editHistory.redo),
      undoable: editHistory.canUndo,
      redoable: editHistory.canRedo,
    },
  }

  useEffect(() => {
    editingRuntime.setOnError((error) => {
      toastMsg(error?.message || String(error))
      // 结果未知的写入不能直接放开下一次写：先只读核对历史，成功才解冻。
      if (isUncertainWriteError(error)) void reconcileEditWriteRef.current?.()
    })
    return editingRuntime.install()
  }, []) // eslint-disable-line react-hooks/exhaustive-deps

  useEffect(() => {
    editingRuntime.setObjectProvider({
      getState: () => editingObjectStateRef.current,
      handlers: {
        selectAll: () => {
          selectionCommandsRef.current.selectAll?.()
          return { operation: 'selectAll' }
        },
        copy: async () => {
          // ED-030：只读源也允许复制。完整内容由宿主从源文件导出，前端只负责
          // 校验容量并写入带版本/种类的 envelope；不写 DB、不写源文件。
          const ids = selectionRef.current?.ids || []
          const exported = await api.exportSymbols(ids)
          const items = Array.isArray(exported?.items) ? exported.items : []
          if (items.length === 0) throw new Error('export returned no symbols')
          const summary = tRef.current('topbar.clipboardSummary', { count: items.length })
          const envelope = buildEnvelope(items, { summary })
          await copyEnvelope(envelope)
          return { operation: 'copy', count: items.length }
        },
        cut: async () => {
          // ED-040：剪切只建立宿主会话内的移动意图，不删源、不改文件/DB。
          const ids = selectionRef.current?.ids || []
          const previous = pendingCutRef.current
          if (previous?.token) api.clearCut(previous.token).catch(() => {})
          let cut
          try {
            cut = await api.cutSymbols(ids)
          } catch (cause) {
            // 命令服务只认 code；HTTP 层把服务端错误码放在 payload.code。
            cause.code = cause?.payload?.code || 'cut_failed'
            throw cause
          }
          if (!cut?.ok) {
            const failure = new Error(cut?.error || tRef.current('topbar.cutFailed', { error: '' }))
            failure.code = cut?.code
            throw failure
          }
          const items = Array.isArray(cut.items) ? cut.items : []
          const summary = cut.summary || tRef.current('topbar.clipboardSummary', { count: items.length })
          const envelope = buildEnvelope(items, { summary })
          try {
            await copyEnvelope(envelope)
          } catch (cause) {
            // 剪贴板写失败时释放 token：源对象仍完整，界面上不留假待移动标记。
            api.clearCut(cut.token).catch(() => {})
            throw cause
          }
          const intent = {
            token: cut.token,
            items,
            signature: cutSignature(items),
            ids: moveDirectItems(items).map(item => item.uuid),
          }
          pendingCutRef.current = intent
          setPendingCut(intent)
          return { operation: 'cut', count: intent.ids.length }
        },
        paste: async () => {
          // 在用户事件里才读剪贴板；无前缀的普通文本不是符号内容。
          const text = await readClipboardText()
          if (!text) throw new ClipboardError('clipboardEmpty', 'clipboard is empty')
          const envelope = parseEnvelope(text)
          if (!envelope) throw new ClipboardError('clipboardFormat', 'clipboard has no symbol payload')
          const cut = pendingCutRef.current
          if (cut && envelopeMatchesCut(envelope, cut)) {
            // 剪贴板仍是剪切时那份 → 走移动；真正删除源由宿主在提交时一次完成。
            setPasteIntent({
              mode: 'move', token: cut.token, items: cut.items,
              summary: tRef.current('topbar.moveSummary', { count: cut.ids.length }),
              sourceLibraryId: cut.items.find(item => !item.dependency)?.library_id || '',
            })
            return { operation: 'paste', deferred: true, count: cut.ids.length }
          }
          if (cut) {
            // 剪贴板被换掉：源对象保留，本地待移动标记作废（ED-044）。
            pendingCutRef.current = null
            setPendingCut(null)
            api.clearCut(cut.token).catch(() => {})
          }
          setPasteIntent({ items: envelope.items, summary: envelope.summary })
          // 目标与冲突由对话框确认，命令本身先返回 deferred，不重复提交。
          return { operation: 'paste', deferred: true, count: envelope.items.length }
        },
        undo: async () => {
          let outcome
          try {
            outcome = await api.undoEdit()
          } catch (cause) {
            cause.code = cause?.payload?.code || 'history_failed'
            throw cause
          }
          await afterHistoryApplyRef.current(outcome)
          return { operation: 'undo', count: outcome?.count ?? 0 }
        },
        redo: async () => {
          let outcome
          try {
            outcome = await api.redoEdit()
          } catch (cause) {
            cause.code = cause?.payload?.code || 'history_failed'
            throw cause
          }
          await afterHistoryApplyRef.current(outcome)
          return { operation: 'redo', count: outcome?.count ?? 0 }
        },
      },
    })
    return () => editingRuntime.setObjectProvider(null)
  }, [])

  // Frontend plugins and the legacy manifest adapter share the same outlets.
  useEffect(() => {
    const requirePublished = async (read, source) => {
      const outcome = committedRefreshOutcome(await Promise.allSettled([read]), [source])
      if (outcome.status !== 'published') {
        throw new Error(outcome.details[0]?.error || `Refresh ${source} ${outcome.status}`)
      }
    }
    appPluginRuntime.setRefresh({
      symbols: () => {
        const query = queryRef.current
        return requirePublished(loadSymbolsTracked(query.search, query.targetLib), 'symbols')
      },
      libraries: () => requirePublished(loadLibrariesTracked(), 'libraries'),
      status: () => requirePublished(loadStatusTracked(), 'status'),
    })
  }, [loadSymbolsTracked, loadLibrariesTracked, loadStatusTracked])

  useEffect(() => {
    appPluginRuntime.setScope({
      workspaceId: activeLib || null,
      selectedSymbolId: selected?.id ?? null,
      libraryFilterId: targetLib || null,
    })
  }, [activeLib, selected, targetLib])

  useEffect(() => {
    let alive = true
    appPluginRuntime.start().then(() => {
      if (alive) setPluginsReady(true)
    }).catch((error) => {
      appPluginRuntime.host.diagnostics.push({
        code: 'app/plugin-load-failed',
        severity: 'error',
        message: error?.message || String(error),
      })
    })
    return () => { alive = false }
  }, [])

  // 刷新后首次打开底部面板时恢复宿主仍在执行/已结束的任务。只读一次插件列表，
  // 不重建任务、不扫描全部插件；终态作为摘要，非终态交给同一任务的观察适配器。
  useEffect(() => {
    if (!pluginsReady || !workbench.layout.bottomPanel.visible) return
    const pluginIds = appPluginRuntime.loader.getSnapshot()
      .filter(plugin => plugin.enabled)
      .map(plugin => plugin.id)
    void recoverTasks(pluginIds)
  }, [pluginsReady, workbench.layout.bottomPanel.visible])

  async function switchWorkspace(id) {
    center.ensureHomeOpen()
    setSettings(prev => ({ ...prev, active_component_library: id }))
    queryRef.current.workspace = id
    // Context change → reset the whole query state (selection, keyword, lib)
    clearSymbolSelection(); setFilter(''); setIssueFilter(false); loadLibraries()
    // 起始：同步清空 UI+ref 并取一次空查询；保存完成后按“最新” ref 刷新，
    // 用户在等待期间输入的新查询不会被这次空查询覆盖。
    await switchWorkspaceQuery({
      resetQuery: (q, lib) => { setSearch(q); setTargetLib(lib) },
      loadFresh: (q, lib) => loadSymbols(q, lib),
      save: () => api.saveConfig({ active_component_library: id }),
      refresh: refreshSymbols,
    })
  }

  async function selectLibrary(libId) {
    center.ensureHomeOpen()
    setFilter(''); clearSymbolSelection(); setTargetLib(libId)
    loadSymbols(queryRef.current.search, libId)
  }

  const dataReadyRef = useRef({ configReady: false, compLibrariesReady: false })
  dataReadyRef.current = { configReady, compLibrariesReady }

  useEffect(() => desktopEvents.start(), [])

  useEffect(() => {
    const watch = watchDesktopData({
    canRead: () => !matchingWriteRef.current,
    readStatus: loadStatusTracked,
    refreshLibraries: loadLibraries,
    syncData(version) {
      const current = symbolPages.getSnapshot()
      const { configReady: cfgReady, compLibrariesReady: compReady } = dataReadyRef.current
      if (!cfgReady || !compReady || current.loading
          || editRefreshRef.current?.status === 'refreshing') return false
      const visible = current.version
      if (!visible || visible.instance_id !== version.instance_id || visible.data_revision < version.data_revision) {
        void refreshSymbols()
      }
      return true
    },
    })
    matchingWatchRef.current = watch
    return () => { matchingWatchRef.current = null; watch() }
  }, [loadLibraries, loadStatusTracked, refreshSymbols, symbolPages])

  // Keep the 1s heartbeat until the Linux and macOS external-browser sessions
  // pass the same lifecycle acceptance as WebView2 and headless mode.
  useEffect(() => {
    const session = startDesktopSession({
      fetchFn: fetch,
      setTimer: setTimeout,
      clearTimer: clearTimeout,
      statusUrl: `${API}/status`,
      issueStatusToken: () => heartbeatCallbacksRef.current?.beginHeartbeatStatus(),
      onStatus: (event) => heartbeatCallbacksRef.current?.publishHeartbeatStatus(event),
    })
    return () => session.stop()
  }, [])

  // Classify / check / match
  const [showDuplicateScan, setShowDuplicateScan] = useState(false)
  async function locateDuplicate(member, signal) {
    const before = JSON.stringify(currentSymbolQuery())
    const query = symbolQuery({ library: member.library_id,
      component_library_id: member.component_library_id })
    const { page, commit } = await symbolPages.readLocation(query, member.id, signal)
    if (signal.aborted) return
    if (before !== JSON.stringify(currentSymbolQuery()) || !page.items.some(row => row.id === member.id)
        || !commit()) throw new Error(t('duplicates.locateFailed'))
    center.ensureHomeOpen()
    queryRef.current.workspace = member.component_library_id || ''
    setSettings(previous => ({ ...previous, active_component_library: member.component_library_id || '' }))
    setSearch('')
    setTargetLib(member.library_id)
    setFilter('')
    setIssueFilter(false)
    setSelection({ ids: [member.id], activeId: member.id, anchorId: member.id })
    setScrollRequest({ id: member.id, index: page.located_index, seq: ++scrollSeqRef.current })
  }

  const [classifyResult, setClassifyResult] = useState(null)
  const [classifyRefresh, setClassifyRefresh] = useState(null)
  const classifyLock = useRef(false)
  const classifyReadLock = useRef(false)
  const classifyAwaitingRefresh = useRef(false)
  const classifyLastReport = useRef(null)
  const classifyLastRefresh = useRef(null)
  const classifyReconciledHost = useRef(null)
  const [matchList, setMatchList] = useState(null)

  const refreshClassifyViews = useCallback(async (restart = false) => {
    if (classifyReadLock.current || !classifyAwaitingRefresh.current) return
    classifyReadLock.current = true
    setClassifyRefresh({ status: 'pending' })
    try {
      const result = await refreshMatchingViews(classifyLastReport.current, classifyLastRefresh.current, restart === true)
      classifyLastRefresh.current = result
      setClassifyRefresh(result)
      classifyAwaitingRefresh.current = !result.discarded && result.status !== 'published'
    } catch (cause) {
      setClassifyRefresh({ status: 'failed', details: [{ source: 'classifying.sources.interface', error: cause.message }] })
    } finally { classifyReadLock.current = false }
  }, [refreshMatchingViews])

  useEffect(() => {
    if (classifyReadLock.current || !classifyAwaitingRefresh.current) return
    if (receiptHostChanged(status, classifyLastReport.current)
        && classifyReconciledHost.current !== status.version.instance_id) {
      classifyReconciledHost.current = status.version.instance_id
      void refreshClassifyViews(true)
      return
    }
    if (!statusConfirmsReceipt(status, classifyLastReport.current)) return
    const refresh = classifyLastRefresh.current
    if (!refresh?.details?.some(item => item.source === 'classifying.sources.status'
        && item.status !== 'published')) return
    const details = refresh.details.filter(item => item.source !== 'classifying.sources.status')
    const pending = details.some(item => item.status !== 'published')
    const result = { status: pending ? 'failed' : 'published', details }
    classifyLastRefresh.current = result
    classifyAwaitingRefresh.current = pending
    setClassifyRefresh(result)
  }, [status, classifyRefresh, refreshClassifyViews])

  async function classify() {
    // Toolbar 与 Inspector 共用同步锁；待刷新时重新打开已提交报告，不再发写请求。
    if (classifyLock.current || classifyReadLock.current) return
    if (classifyAwaitingRefresh.current && classifyLastReport.current) {
      setClassifyResult(classifyLastReport.current)
      return
    }
    const selectedLibrary = queryRef.current.targetLib
    const packageId = settings.active_component_library ?? activeLib
    const library = selectedLibrary && libraries.find(item => item.id === selectedLibrary)
    const pkg = packageId && compLibraries.find(item => item.id === packageId)
    if ((selectedLibrary && !library) || (!selectedLibrary && packageId && !pkg)) {
      toastMsg(t('matching.scopeUnavailable'))
      return
    }
    const scope = library ? { library_id: library.id } : pkg ? { component_library_id: pkg.id } : {}
    const scopeLabel = library
      ? [compLibraries.find(item => item.id === library.component_library_id)?.name, library.name].filter(Boolean).join(' / ')
      : pkg?.name || t('matching.allLibraries')
    if (!beginMatchingWrite()) return
    classifyLock.current = true
    setClassifyResult(null)
    classifyLastRefresh.current = null
    classifyReconciledHost.current = null
    setClassifyRefresh(null)
    toastMsg(t('toast.classifying', { scope: scopeLabel }))
    try {
      let r
      try { r = await api.classify(scope) }
      catch (cause) {
        if (isMatchingReport(cause.payload)) r = cause.payload
        else throw cause
      }
      if (!isMatchingReport(r)) {
        if (!r?.summary && (r?.ok === false || typeof r?.error === 'string')) {
          toastMsg(t('toast.failed', { error: r.error || t('toast.failedUnknown') }))
          return
        }
        throw new Error(t('classifying.invalidResponse'))
      }
      // 有可信报告就保留真实提交计数，即使 ok:false 或 HTTP 非2xx。
      r = { ...r, scopeLabel }
      classifyLastReport.current = r
      classifyAwaitingRefresh.current = true
      setClassifyResult(r)
      await refreshClassifyViews()
    } catch (cause) {
      const rejected = cause.kind === 'http' && !cause.payload?.summary
        && cause.payload?.ok === false && typeof cause.payload.error === 'string'
      toastMsg(rejected ? t('toast.failed', { error: cause.payload.error })
        : t('classifying.resultUnknown', { error: cause.message }))
    } finally {
      classifyLock.current = false
      endMatchingWrite()
    }
  }
  function toggleIssues() {
    setIssueFilter(prev => !prev)
    setFilter('')
    clearSymbolSelection()
  }

  async function checkCorrespondence() {
    // 用本次请求的返回值，不要读刷新前的 issues 状态
    const list = await loadIssues()
    if (!list) { toastMsg(t('toast.loadFailed')); return }
    toastMsg(list.length === 0 ? t('toast.noIssues') : t('toast.issuesFound', { count: list.length }))
  }
  async function autoMatch() {
    // useRequest.load returns the fresh data — the `matches` state is stale here
    const list = await loadMatches() || []
    setMatchList(list)
  }

  // Library operations
  const [showCreateLib, setShowCreateLib] = useState(false)
  async function deleteSymbol(sym) {
    if (!(await showConfirm(t('confirm.deleteSymbol', { name: sym.name })))) return
    if (!beginAppObjectWrite()) return
    try {
      const r = await api.deleteSymbol(sym.id)
      if (r?.ok) {
        toastMsg(t('toast.deleted', { name: '', extra: '' }))
        setSelection(current => removeFromSelection(current, sym.id))
        refreshSymbols(); loadStatus(); refreshEditHistory()
      }
      else toastMsg(r?.error || t('toast.failedUnknown'))
    } catch (cause) {
      toastMsg(cause?.message || t('toast.failedUnknown'))
    } finally { endAppObjectWrite() }
  }

  // ---- Sidebar 六组意图：状态、加载与筛选都留在 App，区块只发意图 ----
  // “All” 保留关键词（那是用户输入）：清筛选与选中，只同步清 targetLib 并按最新
  // ref 刷新一次（原先区块里的重复 clear 合并到这里，不重复发 GET）
  function selectAllSymbols() {
    center.ensureHomeOpen()
    setFilter(''); setIssueFilter(false); clearSymbolSelection()
    selectAllQuery({ resetTargetLib: setTargetLib, refresh: refreshSymbols })
  }
  function selectIssues() { center.ensureHomeOpen(); toggleIssues(); clearSymbolSelection() }
  function runAutoMatch() { autoMatch(); clearSymbolSelection() }
  function selectType(id) { center.ensureHomeOpen(); setFilter(id); clearSymbolSelection() }
  const clearTypeFilter = useCallback(() => { setFilter(''); clearSymbolSelection() }, [setFilter, clearSymbolSelection])
  const clearIssueFilter = useCallback(() => { setIssueFilter(false); clearSymbolSelection() }, [setIssueFilter, clearSymbolSelection])
  const clearLibraryFilter = useCallback(() => {
    setTargetLib('')
    clearSymbolSelection()
    loadSymbols(queryRef.current.search, '')
  }, [setTargetLib, clearSymbolSelection, loadSymbols])
  const clearSearch = useCallback(() => {
    setSearch('')
    loadSymbols('', queryRef.current.targetLib)
  }, [setSearch, loadSymbols])
  function openSettings() { loadSettings(); center.select(CENTER_SETTINGS) }
  function requestDeleteLibrary(request) { setPendingDeleteLib(request) }
  async function togglePluginEnabled(plugin) {
    const next = plugin.enabled === false
    try {
      await appPluginRuntime.loader.setEnabled(plugin.id, next)
      await loadPlugins()
      toastMsg(t(next ? 'plugin.enabled' : 'plugin.disabled'))
    } catch (error) {
      toastMsg(error?.message || String(error))
    }
  }

  // 元件类型页的写入入口：弹窗和中心页共用同一套成功/失败回报。
  const saveComponentType = useCallback(async (payload) => {
    const r = await mutateCompType(payload)
    if (r.ok && payload.action === 'add') toastMsg(t('toast.added', { name: payload.name }))
    return r
  }, [mutateCompType, toastMsg, t])
  const removeComponentType = useCallback(async (item) => {
    const r = await mutateCompType({ action: 'remove', id: item.id })
    if (r.ok) toastMsg(t('toast.removed', { name: item.name }))
    // 待刷新/无有效快照时写入被冻结：如实说明没有提交，而不是报一个假失败
    else if (r.blocked) toastMsg(r.error || t('types.writeBlocked'))
    // 被引用的类型不能删：引用数量如实回报
    else toastMsg(r.references ? t('toast.typeInUse', { count: r.references }) : (r.error || t('toast.failedUnknown')))
    return r
  }, [mutateCompType, toastMsg, t])

  // 侧栏统计来自搜索及子库聚合，独立于当前类型、问题和元件库包筛选。
  const typeList = useMemo(() => (symbolPage.facets?.type_counts || [])
    .map(({ type_id, count }) => [type_id, type_id, count]), [symbolPage.facets])

  // 列表用 UUID 区分同名符号；来源名从当前库快照取，不把展示名写进对象。
  const libraryNames = useMemo(() => {
    const map = {}
    libraries.forEach(l => { map[l.id] = l.name })
    return map
  }, [libraries])

  const { bottomProblems, totalProblemsCount } = useMemo(() => {
    const list = []
    let nonIssueCount = 0
    const add = (source, error) => {
      if (error) {
        nonIssueCount += 1
        list.push({ source, severity: 'error', message: error.message || String(error) })
      }
    }
    add('symbols', symbolsError)
    add('libraries', librariesError)
    add('types', compTypesError)
    for (const issue of issues.slice(0, 200)) {
      list.push({
        source: issue.symbol || 'check',
        severity: issue.severity || 'warning',
        message: issue.issue || String(issue.message || ''),
      })
    }
    for (const task of taskSnapshot.tasks) {
      if (task.state === 'failed' && task.error) {
        nonIssueCount += 1
        list.push({ source: task.pluginId || task.action, severity: 'error', message: task.error })
      }
    }
    return { bottomProblems: list, totalProblemsCount: nonIssueCount + issues.length }
  }, [symbolsError, librariesError, compTypesError, issues, taskSnapshot.tasks])

  const activeFilters = useMemo(() => {
    const chips = []
    if (filter) {
      const fallbackName = (typeList.find(([id]) => id === filter) || [])[1] || filter
      const label = typeLabelOf(typeMap, filter, fallbackName) || t('app.typeUnknown')
      chips.push({ kind: 'type', kindLabel: t('toolbar.filterType'), label, onClear: clearTypeFilter })
    }
    if (issueFilter) {
      chips.push({ kind: 'issues', kindLabel: t('toolbar.filterStatus'), label: t('toolbar.filterIssuesOnly'), onClear: clearIssueFilter })
    }
    if (targetLib) {
      chips.push({ kind: 'library', kindLabel: t('toolbar.filterLibrary'), label: libraryNames[targetLib] || targetLib, onClear: clearLibraryFilter })
    }
    return chips
  }, [filter, issueFilter, targetLib, typeList, typeMap, libraryNames, t, clearTypeFilter, clearIssueFilter, clearLibraryFilter])

  const centerPageLabels = useMemo(() => ({
    [CENTER_SETTINGS]: t('settings.title'),
    [CENTER_TYPES]: t('types.componentTypes'),
    [CENTER_MATCHING]: t('matching.title'),
  }), [t])
  const tabFor = useCallback((key) => {
    if (key === CENTER_HOME) return { id: key, label: t('sidebar.allSymbols'), closable: true }
    if (key.startsWith('view:')) {
      const viewId = key.slice(5)
      const entry = viewEntries.find((item) => item.options.id === viewId)
      return { id: key, label: entry?.options?.label || viewId, closable: true }
    }
    return { id: key, label: centerPageLabels[key] || key, closable: true }
  }, [centerPageLabels, t, viewEntries])
  // 内建页有固定父链：设置 → 元件类型 → 匹配规则。
  const breadcrumbFor = useCallback((active) => {
    const workspace = { label: t('sidebar.workspaceTitle'), page: CENTER_HOME }
    const settings = { label: t('settings.title'), page: CENTER_SETTINGS }
    const types = { label: t('types.componentTypes'), page: CENTER_TYPES }
    const matching = { label: t('matching.title'), page: CENTER_MATCHING }
    if (!active) return [workspace]
    if (active === CENTER_SETTINGS) return [workspace, settings]
    if (active === CENTER_TYPES) return [workspace, settings, types]
    if (active === CENTER_MATCHING) return [workspace, settings, types, matching]
    const tab = tabFor(active)
    return tab?.label ? [workspace, { label: tab.label, page: active }] : [workspace]
  }, [t, tabFor])

  const breadcrumbTrailingFor = useCallback((active) => {
    if (active !== CENTER_HOME) return null
    return (
      <span className="center-heading-meta" data-testid="center-library-counts"
        title={libraryStatsNotice || undefined}
        aria-label={`${t('sidebar.allSymbols')}: ${libraryStatsText}`}>
        {libraryStatsText}
      </span>
    )
  }, [libraryStatsNotice, libraryStatsText, t])

  // 页面只按身份渲染；分组容器负责把每组的全部页面 keep-alive，切组/切页不丢内部状态。
  const renderCenterPage = (key) => {
    if (key.startsWith('view:')) {
      const viewId = key.slice(5)
      const entry = viewEntries.find((item) => item.options.id === viewId)
      if (!entry) return null
      return (
        <div className="plugin-view">
          <PluginEntry host={appPluginRuntime.host} slot="app.view" entry={entry} />
        </div>
      )
    }
    if (key === CENTER_SETTINGS) {
      return (
        <SettingsModal inline {...{settings, setSettings, compLibraries, loadCompLibraries,
          onClose: () => center.close(CENTER_SETTINGS), refreshSymbols, loadLibraries, loadStatus, toastMsg, showConfirm,
          onRequestDelete: setPendingDeleteLib, workspaceId: activeLib, dark, onToggleTheme: toggleDark,
          onOpenTool: (tool) => ({
            plugins:   () => { loadPlugins(); setShowPlugins(true) },
            compTypes: () => { loadCompTypes(); center.select(CENTER_TYPES) },
          }[tool]?.())}} />
      )
    }
    if (key === CENTER_TYPES) {
      return (
        <TypeModal inline title={t('types.componentTypes')} items={compTypes}
          onClose={() => center.close(CENTER_TYPES)}
          loading={compTypesLoading} loadError={compTypesError} stale={compTypesStale}
          onRetryLoad={loadCompTypes} canWrite={compTypesWritable}
          onOpenMatching={() => center.select(CENTER_MATCHING)}
          onSave={saveComponentType} onRemove={removeComponentType} />
      )
    }
    if (key === CENTER_MATCHING) {
      return (
        <TypeMatchingModal inline open types={compTypes} typeMap={typeMap}
          onClose={() => center.close(CENTER_MATCHING)}
          onRefreshCommitted={refreshMatchingViews} status={status}
          beginWrite={beginMatchingWrite} endWrite={endMatchingWrite}
          packages={compLibraries} libraries={libraries} activePackageId={activeLib} />
      )
    }
    return (
      <>
        <Toolbar {...{
          classify, checkCorrespondence, autoMatch, showDuplicates: () => setShowDuplicateScan(true), workspaceId: activeLib, status, search, setSearch, loadSymbols,
          onSearch: (q) => loadSymbols(q, queryRef.current.targetLib),
          activeFilters, onClearAllFilters: selectAllSymbols,
        }} />
        <SymbolTable {...{
          symbols: shown ? symbols : [], selection, onSelect: selectSymbol, onClearSelection: clearSymbolSelection,
          pagination: { ...symbolPage, total: shown ? resultTotal : 0,
            rowAt: symbolPages.rowAt, loadWindow: shown ? symbolPages.loadWindow : undefined },
          filter, issueFilter, hasLibraryFilter: Boolean(targetLib), search,
          compact: Boolean(workbench.layout.compactRows),
          typeMap, workspaceId: activeLib, libraryNames,
          pendingCutIds: pendingCut ? new Set(pendingCut.ids) : null,
          loading: symbolsLoading || !shown, error: shown ? symbolsError : null, onRetry: refreshSymbols,
          onCommandResult: reportEditingResult,
          onOpenSettings: openSettings,
          onClearFilters: selectAllSymbols,
          onClearSearch: clearSearch,
          scrollRequest,
        }} />
      </>
    )
  }

  return (
    <OverlayProvider>
      <div className={dark ? 'app dark' : 'app'}>
      <div id="loading" style={{ display: loading ? 'block' : 'none' }} />

      <EscapeCutClearer active={Boolean(pendingCut)} onClear={clearPendingCut} />
      <TopBar toastMsg={toastMsg} controller={workbench}
        editScopeKey={`${activeLib}:${center.activeGroupId}:${center.active}`} />

      <div className="app-body">
        <Workbench
          controller={workbench}
          activities={sidebarActivities}
          host={appPluginRuntime.host}
          onOpenSettings={openSettings}
          sidebarProps={{
            workspace: { items: compLibraries, selectedId: activeLib, onSelect: switchWorkspace },
            navigation: {
              activeAll: center.active === CENTER_HOME && !filter && !issueFilter,
              activeIssues: center.active === CENTER_HOME && issueFilter,
              allCount: formattedSymbolTotal,
              allCountTitle: libraryStatsNotice || undefined,
              allCountLabel: `${t('sidebar.allSymbols')}: ${formattedSymbolTotal}`,
              issuesCount: issues.length, matchesCount: matches.length,
              onSelectAll: selectAllSymbols, onSelectIssues: selectIssues, onAutoMatch: runAutoMatch,
            },
            types: { items: typeList, metadata: typeMap, selectedId: filter, onSelect: selectType },
            libraries: { items: libraries, workspaceId: activeLib, selectedId: targetLib,
                         onSelect: selectLibrary, onDeleteRequest: requestDeleteLibrary },
            views: { items: viewEntries, selectedId: center.active, onSelect: center.selectView,
                     onOpenPlugin: openPluginView },
          }}
          main={(
            <CenterGroups
              center={center}
              tabFor={tabFor}
              breadcrumbFor={breadcrumbFor}
              breadcrumbTrailingFor={breadcrumbTrailingFor}
              renderPage={renderCenterPage}
            />
          )}
          inspector={<Inspector {...{
            selected, selectionCount: selection.ids.length, onClearSelection: clearSymbolSelection,
            classify, onDeleteSymbol: deleteSymbol, onRefresh: refreshSymbols, toastMsg, typeMap, workspaceId: activeLib, libraryNames,
          }} />}
          bottomTasks={taskSnapshot.tasks}
          bottomProblems={bottomProblems}
          bottomProblemsTotal={totalProblemsCount}
          statusbar={(
            <div className="statusbar">
              <span className="statusbar-results" data-testid="status-results">
                {resultTotal !== workspaceTotal
                  ? t('status.resultOfWorkspace', {
                      count: formatNumber(resultTotal, i18n.language),
                      total: formatNumber(workspaceTotal, i18n.language),
                    })
                  : t('status.result', { count: formatNumber(resultTotal, i18n.language) })}
              </span>
              {selection.ids.length > 0 && (
                <span className="statusbar-selection" data-testid="status-selection">
                  <span className="statusbar-dot" aria-hidden="true">·</span>
                  <span>{t('status.selectedShort', { count: formatNumber(selection.ids.length, i18n.language) })}</span>
                  <button type="button" className="statusbar-button statusbar-link"
                    onClick={clearSymbolSelection}>{t('app.clearSelection')}</button>
                </span>
              )}
              {/* 加载失败要显示出来：空列表和「请求挂了」不是一回事 */}
              {(symbolsError || librariesError) && (
                <span className="statusbar-error">
                  {t('status.loadFailed', { error: (symbolsError || librariesError)?.message || '' })}
                </span>
              )}
              <span className="statusbar-divider" aria-hidden="true" />
              <span className="statusbar-item-group">
                <button type="button" className="statusbar-button" data-testid="status-tasks"
                  onClick={() => workbench.openBottomPanel('tasks')}
                  title={t('workbench.tasks')}>
                  <Icon name="tasks" size={12} />
                  <span>{t('status.tasks', { count: formatNumber(taskSnapshot.tasks.length, i18n.language) })}</span>
                </button>
                <button type="button" className="statusbar-button" data-testid="status-problems"
                  onClick={() => workbench.openBottomPanel('problems')}
                  title={t('workbench.problems')}>
                  <Icon name="issue" size={12} />
                  <span>{t('status.problems', { count: formatNumber(totalProblemsCount, i18n.language) })}</span>
                </button>
              </span>
              {/* 全库统计与上方「当前结果/已选择」分开：未知或过期时保留占位/旧值，并给出可访问说明 */}
              <span className="statusbar-library-counts" data-testid="status-library-counts" role="status"
                aria-label={`${t('sidebar.allSymbols')}: ${libraryStatsText}`}
                title={libraryStatsNotice || libraryTotalsText}>
                {libraryTotalsText}
              </span>
            </div>
          )}
        />
      </div>

      <div id="toast" className={toast ? 'show' : ''}>{toast}</div>

      {editRefresh && (
        <div
          className={`edit-refresh-notice ${editRefresh.status}`}
          data-testid="edit-refresh-notice"
          role={editRefresh.status === 'failed' ? 'alert' : 'status'}
          aria-live={editRefresh.status === 'failed' ? 'assertive' : 'polite'}>
          <span className="edit-refresh-message">
            {editRefresh.status === 'refreshing' && t('topbar.commitRefreshing')}
            {editRefresh.status === 'superseded' && t('topbar.commitRefreshSuperseded')}
            {editRefresh.status === 'failed' && (editRefresh.missingCount > 0
              ? editRefresh.error
              : t('topbar.commitRefreshFailed', { error: editRefresh.error || t('toast.failedUnknown') }))}
          </span>
          {editRefresh.status !== 'refreshing' && (
            <span className="edit-refresh-actions">
              <button type="button" className="statusbar-button"
                onClick={retryEditRefresh}>{t('topbar.commitRefreshRetry')}</button>
              <button type="button" className="statusbar-button"
                onClick={dismissEditRefresh}>{t('topbar.dismiss')}</button>
            </span>
          )}
        </div>
      )}

      <ImportingModal onDone={() => { loadLibraries(); refreshSymbols(); loadStatus(); }} />

      {showDuplicateScan && <DuplicateScanModal onClose={() => setShowDuplicateScan(false)}
        onLocate={locateDuplicate} packages={compLibraries} libraries={libraries}
        activePackageId={settings.active_component_library ?? activeLib} status={status} />}
      {classifyResult && <ClassifyResultModal result={classifyResult} refresh={classifyRefresh}
        onRetryRefresh={refreshClassifyViews} onClose={() => {
          if (!classifyLock.current && !classifyReadLock.current) setClassifyResult(null)
        }} />}
      {matchList && <MatchSuggestModal matches={matchList} onClose={() => setMatchList(null)} />}

      {pasteIntent && (
        <PasteTargetDialog
          intent={pasteIntent}
          libraries={pasteTargets}
          initialTargetId={targetLib || selected?.library_id || pasteTargets[0]?.id || ''}
          onClose={() => setPasteIntent(null)}
          onBeforeCommit={() => { pasteOriginRef.current = readEditRefreshContext() }}
          onCommitted={(result, plan) => {
            const isMove = pasteIntent?.mode === 'move'
            setPasteIntent(null)
            if (isMove) {
              pendingCutRef.current = null
              setPendingCut(null)
            }
            // 提交成功不等于界面已生效：先按 UUID 刷新并核对目标库中的对象，
            // 全部发布后才选中并提示成功；失败保留旧列表/查询并可只读重试。
            const rows = isMove
              ? (Array.isArray(result?.moved) ? result.moved : [])
              : (Array.isArray(result?.created) ? result.created : [])
            const ids = rows.map(item => (typeof item === 'string' ? item : item?.uuid)).filter(Boolean)
            const targetLibraryId = plan?.target?.library_id || queryRef.current.targetLib || ''
            const start = pasteOriginRef.current
            const end = readEditRefreshContext()
            const locate = start?.intentEpoch === end.intentEpoch && start?.workspaceId === end.workspaceId
              && start?.route === end.route
            void runEditRefresh({
              kind: isMove ? 'move' : 'paste',
              ids: locate ? ids : [],
              query: locate ? { search: '', targetLib: targetLibraryId } : { ...queryRef.current },
              targetLibraryId: locate ? targetLibraryId : '',
              locate,
              requireAll: locate,
              successKey: isMove ? 'topbar.moveSuccess' : 'topbar.pasteSuccess',
              successParams: { count: rows.length || ids.length },
            })
          }}
        />
      )}
      {showCreateLib && <CreateLibraryModal onClose={() => setShowCreateLib(false)} loadLibraries={loadLibraries} toastMsg={toastMsg} />}
      {showPlugins   && <PluginsModal   {...{plugins, onClose: () => setShowPlugins(false), onTogglePlugin: togglePluginEnabled}} />}

      {/* Confirm Dialog */}
      {confirmState.open && (
        <ConfirmDialog
          title={confirmState.title || t('confirm.title')}
          message={confirmState.message}
          confirmLabel={confirmState.confirmLabel || t('confirm.ok')}
          cancelLabel={t('confirm.cancel')}
          danger={confirmState.danger}
          onConfirm={handleConfirmYes}
          onCancel={handleConfirmNo}
        />
      )}
      {pendingDeleteLib && (
        <DeleteLibraryModal
          request={pendingDeleteLib}
          onClose={() => setPendingDeleteLib(null)}
          onConfirm={confirmDeleteLib} />
      )}
      </div>
    </OverlayProvider>
  )
}
