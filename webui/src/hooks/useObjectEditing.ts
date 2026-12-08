import { useCallback, useEffect, useMemo, useRef, useState, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { editFeedback } from '../editing/feedback.ts'
import { isUncertainWriteError } from '../editing/command-service.ts'
import { createObjectCommands, type CutIntent, type PasteIntent } from '../editing/object-commands.ts'
import { editingRuntime } from '../editing/runtime.ts'
import type { EditPlan, EditReceipt, HistoryEntry, HistoryReceipt } from '../editing/transfer.ts'
import { createEditWriteCoordinator } from '../editing/write-coordinator.ts'
import { createEditRefreshCoordinator, type RefreshRequest } from '../lib/editRefresh.ts'
import { createSymbolBrowser } from '../models/symbol-browser.ts'
import { symbolQuery } from '../models/symbol-pages.ts'

type EditHistory = {canUndo: boolean; canRedo: boolean; undo: HistoryEntry | null; redo: HistoryEntry | null; entries: HistoryEntry[]}

export function useEditableSymbolBrowser(toastMsg: (message: string) => void) {
  const { t } = useTranslation()
  const tRef = useRef(t)
  tRef.current = t
  const [editCoordinator] = useState(() => createEditRefreshCoordinator())
  const [browser] = useState(() => createSymbolBrowser({
    read: api.symbolPage, verify: api.verifySymbolSelection, detail: api.symbol,
    onIntent: editCoordinator.mark,
    onError: () => toastMsg(tRef.current('topbar.selectionReadFailed')),
  }))
  return { browser, editCoordinator }
}

interface Options {
  browser: ReturnType<typeof createSymbolBrowser>
  editCoordinator: ReturnType<typeof createEditRefreshCoordinator>
  homeActive: boolean
  loadLibrariesTracked(): Promise<unknown>
  loadStatusTracked(): Promise<unknown>
  scrollToSymbol(id: string, index?: number | null): void
  toastMsg(message: string): void
}

export function useObjectEditing({ browser, editCoordinator, homeActive, loadLibrariesTracked,
  loadStatusTracked, scrollToSymbol, toastMsg }: Options) {
  const { t } = useTranslation()
  const tRef = useRef(t)
  tRef.current = t
  // 对象粘贴/移动的目标与冲突确认（ED-031/032、ED-042）；粘贴只在前端持有
  // 待提交的剪贴板内容，移动只持有宿主 token 与直接项身份。
  const [pasteIntent, setPasteIntent] = useState<PasteIntent | null>(null)
  const pasteOriginRef = useRef<(ReturnType<typeof editCoordinator.readContext>) | null>(null)
  // 待移动意图（ED-040/044）：宿主 token + 直接项身份，源对象在移动提交前不动。
  const [pendingCut, setPendingCut] = useState<CutIntent | null>(null)
  const [editHistory, setEditHistory] = useState<EditHistory>({ canUndo: false, canRedo: false, undo: null, redo: null, entries: [] })
  // 提交后刷新结果（R6）：只有全部必要读取都发布并真正定位到对象才算成功；
  // 失败时保留旧数据与旧查询，只允许“重试读取”，绝不重发写请求。
  const editRefresh = useSyncExternalStore(editCoordinator.subscribe, editCoordinator.getSnapshot, editCoordinator.getSnapshot)
  const readEditQuery = useCallback(() => {
    const { q, library, component_library_id, type_id, issue_only } = browser.getSnapshot().query
    return { search: q, targetLib: library, workspace: component_library_id, filter: type_id, issueOnly: issue_only }
  }, [browser])
  const pendingCutRef = useRef(pendingCut)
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
      return { status: 'failed', error: asApiError(error).message }
    }
  }, [])
  useEffect(() => { refreshEditHistory() }, [refreshEditHistory])
  const historyLabel = useCallback((entry: HistoryEntry | null) => {
    if (!entry) return ''
    const key = entry.kind === 'move' ? 'topbar.historyMove' : 'topbar.historyPaste'
    return t(key, { count: entry.count ?? 0 })
  }, [t])

  // 提交后的只读刷新（R6/N1）：runEditRefreshFlow 冻结发起时的查询、工作区、
  // 中心页与通知代次；用户随后改搜索/换库/换工作区/第二次编辑都会推进代次，
  // 旧流程只清自己的通知，不再发布旧列表或覆盖新查询。失败时保留旧数据与
  // 旧查询，重试只读；重试前重新核对当前意图，绝不重发粘贴/移动/撤销/重做。
  const readEditRefreshContext = editCoordinator.readContext
  const editRefreshPresenter = useMemo(() => ({
    applyQuery(targetLibraryId: string) {
      // 这是刷新自己的受控迁移，不是用户输入；不能推进意图代次。
      browser.setQuery({ q: '', library: targetLibraryId || '', type_id: '', issue_only: false }, { silent: true })
    },
    select(ids: string[], location?: {id: string; index?: number | null}) {
      browser.replaceSelection({ ids, activeId: ids[0], anchorId: ids[0] })
      if (ids[0]) {
        const index = location?.id === ids[0] ? location.index : undefined
        scrollToSymbol(ids[0], index)
      }
    },
  }), [browser, scrollToSymbol])
  const runEditRefresh = useCallback(async (request: RefreshRequest) => {
    const current = browser.getSnapshot().query
    const query = request.locate
      ? symbolQuery({ library: request.targetLibraryId, component_library_id: current.component_library_id })
      : symbolQuery({ ...current,
        q: request.query?.search ?? current.q,
        library: request.query?.targetLib ?? current.library })
    return editCoordinator.run(request, {
        libraries: loadLibrariesTracked,
        status: loadStatusTracked,
        history: refreshEditHistory,
        symbols: () => browser.readRefreshLocation(query, request.ids),
      }, editRefreshPresenter, toastMsg, (key, params) => tRef.current(key, params))
  }, [browser, editCoordinator, editRefreshPresenter, loadLibrariesTracked, loadStatusTracked,
    refreshEditHistory, toastMsg])
  const retryEditRefresh = useCallback(() => {
    const request = editCoordinator.retry(readEditQuery())
    if (request) return runEditRefresh(request)
  }, [editCoordinator, readEditQuery, runEditRefresh])
  const dismissEditRefresh = editCoordinator.dismiss
  const afterHistoryApply = useCallback(async (outcome: HistoryReceipt) => {
    // 撤销/重做会改变文件与 DB：刷新视图是只读重取，失败不回滚成功结果。
    pendingCutRef.current = null
    setPendingCut(null)
    const ids = (Array.isArray(outcome?.restored) ? outcome.restored : [])
      .map(item => item?.uuid).filter(Boolean)
    await runEditRefresh({
      kind: outcome?.kind || 'history',
      ids,
      query: readEditQuery(),
      targetLibraryId: '',
      locate: false,
      requireAll: false,
      successKey: null,
    })
  }, [readEditQuery, runEditRefresh])
  const afterHistoryApplyRef = useRef(afterHistoryApply)
  afterHistoryApplyRef.current = afterHistoryApply
  // undo/redo 的网络失败可能已经提交：保持写闸门，重新读取历史快照后才解除。
  const editReads = useRef({history: refreshEditHistory, libraries: loadLibrariesTracked, symbols: browser.refresh})
  editReads.current = { history: refreshEditHistory, libraries: loadLibrariesTracked, symbols: browser.refresh }
  const [editWrites] = useState(() => createEditWriteCoordinator(editingRuntime, {
    history: () => editReads.current.history(),
    libraries: () => editReads.current.libraries(),
    symbols: () => editReads.current.symbols(),
    notify: key => toastMsg(tRef.current(key)),
  }))
  const editingView = useRef({ homeActive, pasteIntent, editHistory, historyLabel })
  editingView.current = { homeActive, pasteIntent, editHistory, historyLabel }

  useEffect(() => {
    editingRuntime.setOnResult(result => {
      const message = editFeedback(result, tRef.current)
      if (message) toastMsg(message)
    })
    editingRuntime.setOnError((error, commandId) => {
      if (!commandId) { toastMsg(asApiError(error).message); return }
      // 结果未知的写入不能直接放开下一次写：先只读核对历史，成功才解冻。
      if (isUncertainWriteError(error)) void editWrites.reconcile()
    })
    const uninstall = editingRuntime.install()
    return () => {
      uninstall()
      editingRuntime.setOnError(null)
      editingRuntime.setOnResult(null)
    }
  }, [editWrites, toastMsg])

  useEffect(() => {
    editingRuntime.setObjectProvider({
      getState: () => {
        const live = browser.getSnapshot()
        const { homeActive, pasteIntent, editHistory, historyLabel } = editingView.current
        return {
          domain: 'symbols', supported: homeActive && !pasteIntent,
          count: live.selection.ids.length, total: live.shown ? live.page.total ?? 0 : 0,
          resultsComplete: live.allLoaded, writable: live.selectionWritable,
          busy: false, unsupported: [], clipboard: { kind: 'unknown' },
          pendingCutCount: pendingCutRef.current?.ids.length ?? 0,
          history: { undoLabel: historyLabel(editHistory.undo), redoLabel: historyLabel(editHistory.redo),
            undoable: editHistory.canUndo, redoable: editHistory.canRedo },
        }
      },
      handlers: createObjectCommands({
        selectAll: browser.selectAll,
        getIds: () => browser.getSnapshot().selection.ids,
        getCut: () => pendingCutRef.current,
        updateCut: intent => { pendingCutRef.current = intent; setPendingCut(intent) },
        setPasteIntent,
        translate: (...args) => tRef.current(...args),
        afterHistoryApply: outcome => afterHistoryApplyRef.current(outcome),
      }),
    })
    return () => editingRuntime.setObjectProvider(null)
  }, [browser])

  const onPasteCommitted = (result: EditReceipt, plan: EditPlan | null) => {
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
    const targetLibraryId = plan?.target?.library_id || browser.getSnapshot().query.library || ''
    const start = pasteOriginRef.current
    const end = readEditRefreshContext()
    const locate = start?.intentEpoch === end.intentEpoch && start?.workspaceId === end.workspaceId
      && start?.route === end.route
    void runEditRefresh({
      kind: isMove ? 'move' : 'paste',
      ids: locate ? ids : [],
      query: locate ? { search: '', targetLib: targetLibraryId } : readEditQuery(),
      targetLibraryId: locate ? targetLibraryId : '',
      locate,
      requireAll: locate,
      successKey: isMove ? 'topbar.moveSuccess' : 'topbar.pasteSuccess',
      successParams: { count: rows.length || ids.length },
    })
  }

  return { pendingCut, clearPendingCut, pasteIntent, closePaste: () => setPasteIntent(null),
    beforePasteCommit: () => { pasteOriginRef.current = readEditRefreshContext() },
    onPasteCommitted, editRefresh, retryEditRefresh, dismissEditRefresh, refreshEditHistory, editWrites }
}
