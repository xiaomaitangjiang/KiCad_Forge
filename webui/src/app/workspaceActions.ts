import i18next from 'i18next'
import { api, asApiError } from '../api.ts'
import type { LibraryScope, TypeMutation } from '../models/api-requests.ts'
import type { SymbolRow } from '../models/symbol-response.ts'
import type { DuplicateMember, InstalledPlugin } from '../models/workspace.ts'
import { removeFromSelection } from '../editing/selection-model.ts'
import { UNCLASSIFIED_TYPE_ID, type ComponentType } from '../lib/typeMetadata.ts'
import { symbolQuery } from '../models/symbol-pages.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { CENTER_SETTINGS } from '../workbench/center-tree.ts'
import type { BottomProblem } from '../workbench/BottomPanel.tsx'
import { notify, openConfirm, useDialogStore } from '../stores/dialogStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'
import type { SymbolBrowserStoreState } from '../stores/browserState.ts'
import type { BrowserEngines } from '../stores/browserEngines.ts'
import { readLibraries } from '../queries/useWorkspaceQueries.ts'

const VALID_SYMBOL_ISSUE_FILTERS = new Set([
  'any', 'ok', 'footprint_any', 'model_any',
  'footprint_unassigned', 'footprint_not_found', 'footprint_ambiguous', 'footprint_stale', 'footprint_check_failed',
  'model_unassigned', 'model_stale', 'model_check_failed',
])


type Actions = Pick<SymbolBrowserStoreState,
  'switchWorkspace' | 'selectLibrary' | 'locateSymbol' | 'locateDuplicate' |
  'checkCorrespondence' | 'selectProblem' | 'filterProblemsInList' | 'selectAllSymbols' |
  'selectIssues' | 'runAutoMatch' | 'selectType' | 'selectUnclassified' |
  'viewUnclassifiedInScope' | 'selectIssueType' | 'clearTypeFilter' | 'clearIssueFilter' |
  'clearLibraryFilter' | 'clearSearch' | 'openSettings' | 'confirmDeleteLib' |
  'deleteSymbol' | 'togglePluginEnabled' | 'saveComponentType' | 'removeComponentType'>

export function workspaceActions(get: () => SymbolBrowserStoreState, engines: BrowserEngines): Actions {
  return {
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
        ? (readLibraries().find((lib) => lib.id === nextLibId)?.component_library_id ?? scopeParams.component_library_id ?? '')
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
          void get().loadCompLibraries(); void get().loadLibraries(); dropTarget(); void get().refreshSymbols()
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

  }
}
