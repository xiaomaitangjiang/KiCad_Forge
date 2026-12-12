import i18next from 'i18next'
import { api, asApiError } from '../api.ts'
import type { EditPlan, EditReceipt, HistoryReceipt } from '../editing/transfer.ts'
import { type RefreshRequest } from '../lib/editRefresh.ts'
import { symbolQuery } from '../models/symbol-pages.ts'
import { notify, useDialogStore } from '../stores/dialogStore.ts'
import type { BrowserEngines } from '../stores/browserEngines.ts'
import type { SymbolBrowserStoreState } from '../stores/browserState.ts'

type Actions = Pick<SymbolBrowserStoreState,
  'refreshEditHistory' | 'clearPendingCut' | 'beforePasteCommit' | 'onPasteCommitted' |
  'afterHistoryApply' | 'runEditRefresh' | 'retryEditRefresh' | 'dismissEditRefresh'>

export function editActions(get: () => SymbolBrowserStoreState, engines: BrowserEngines, set: (patch: Partial<SymbolBrowserStoreState>) => void, isActive: () => boolean): Actions & { resetPasteOrigin(): void } {
  let pasteOrigin: ReturnType<typeof engines.editCoordinator.readContext> | null = null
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

  return {
    resetPasteOrigin() { pasteOrigin = null },
    async refreshEditHistory() {
      const current = engines.browser
      try {
        const history = await api.history()
        if (!history?.ok) {
          return { status: 'failed' as const, error: history?.error || '' }
        }
        if (isActive() && engines.browser === current) {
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

  }
}
