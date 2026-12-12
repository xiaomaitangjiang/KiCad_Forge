import { useMemo } from 'react'
import { useTranslation } from 'react-i18next'
import {
  ClassifyResultModal,
  ClassifyScopeModal,
  ConfirmDialog,
  DeleteLibraryModal,
  ImportingModal,
  PluginsModal,
} from '../components/Modals.ts'
import AutoFootprintMatchModal from '../components/AutoFootprintMatchModal.tsx'
import DuplicateScanModal from '../components/DuplicateScanModal.tsx'
import PasteTargetDialog from '../components/PasteTargetDialog.tsx'
import EditRefreshNotice from '../editing/EditRefreshNotice.tsx'
import { useSymbolScope } from '../hooks/useSymbolScope.ts'
import { CENTER_FOOTPRINT_MATCHING } from '../workbench/center-tree.ts'
import { useDialogStore } from '../stores/dialogStore.ts'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'

function ClassifyScopeModalHost() {
  const { t } = useTranslation()
  const compLibraries = useSymbolBrowserStore((s) => s.compLibraries)
  const libraries = useSymbolBrowserStore((s) => s.libraries)
  const settings = useSymbolBrowserStore((s) => s.settings)
  const activeLib = useSymbolBrowserStore((s) => s.activeWorkspaceId)
  const targetLib = useSymbolBrowserStore((s) => s.browserSnap.query.library)
  const closeClassifyScope = useSymbolBrowserStore((s) => s.closeClassifyScope)
  const runClassify = useSymbolBrowserStore((s) => s.runClassify)
  const viewUnclassifiedInScope = useSymbolBrowserStore((s) => s.viewUnclassifiedInScope)

  const model = useSymbolScope(compLibraries, libraries, settings.active_component_library ?? activeLib, t, targetLib)
  return (
    <ClassifyScopeModal
      model={model}
      onStart={() => runClassify(model.scope)}
      onViewUnclassified={(scopeParams) => { closeClassifyScope(); viewUnclassifiedInScope(scopeParams) }}
      onClose={closeClassifyScope}
    />
  )
}

export default function AppModalHost() {
  const { t } = useTranslation()
  const toast = useDialogStore((s) => s.toast)
  const duplicateScanOpen = useDialogStore((s) => s.duplicateScanOpen)
  const setDuplicateScanOpen = useDialogStore((s) => s.setDuplicateScanOpen)
  const autoMatchOpen = useDialogStore((s) => s.autoMatchOpen)
  const setAutoMatchOpen = useDialogStore((s) => s.setAutoMatchOpen)
  const pluginsOpen = useDialogStore((s) => s.pluginsOpen)
  const setPluginsOpen = useDialogStore((s) => s.setPluginsOpen)
  const pendingDeleteLib = useDialogStore((s) => s.pendingDeleteLib)
  const setPendingDeleteLib = useDialogStore((s) => s.setPendingDeleteLib)
  const confirm = useDialogStore((s) => s.confirm)
  const resolveConfirm = useDialogStore((s) => s.resolveConfirm)
  const pasteIntent = useDialogStore((s) => s.pasteIntent)
  const setPasteIntent = useDialogStore((s) => s.setPasteIntent)

  const editRefresh = useSymbolBrowserStore((s) => s.editRefresh)
  const retryEditRefresh = useSymbolBrowserStore((s) => s.retryEditRefresh)
  const dismissEditRefresh = useSymbolBrowserStore((s) => s.dismissEditRefresh)
  const classification = useSymbolBrowserStore((s) => s.classification)
  const compLibraries = useSymbolBrowserStore((s) => s.compLibraries)
  const libraries = useSymbolBrowserStore((s) => s.libraries)
  const plugins = useSymbolBrowserStore((s) => s.plugins)
  const settings = useSymbolBrowserStore((s) => s.settings)
  const status = useSymbolBrowserStore((s) => s.status)
  const typeMap = useSymbolBrowserStore((s) => s.typeMap)
  const activeLib = useSymbolBrowserStore((s) => s.activeWorkspaceId)
  const targetLib = useSymbolBrowserStore((s) => s.browserSnap.query.library)
  const selected = useSymbolBrowserStore((s) => s.browserSnap.selected)

  const loadLibraries = useSymbolBrowserStore((s) => s.loadLibraries)
  const refreshSymbols = useSymbolBrowserStore((s) => s.refreshSymbols)
  const loadStatus = useSymbolBrowserStore((s) => s.loadStatus)
  const loadIssues = useSymbolBrowserStore((s) => s.loadIssues)
  const loadPlugins = useSymbolBrowserStore((s) => s.loadPlugins)
  const locateSymbol = useSymbolBrowserStore((s) => s.locateSymbol)
  const locateDuplicate = useSymbolBrowserStore((s) => s.locateDuplicate)
  const viewUnclassifiedInScope = useSymbolBrowserStore((s) => s.viewUnclassifiedInScope)
  const closeClassifyResult = useSymbolBrowserStore((s) => s.closeClassifyResult)
  const refreshClassifyViews = useSymbolBrowserStore((s) => s.refreshClassifyViews)
  const beforePasteCommit = useSymbolBrowserStore((s) => s.beforePasteCommit)
  const onPasteCommitted = useSymbolBrowserStore((s) => s.onPasteCommitted)
  const togglePluginEnabled = useSymbolBrowserStore((s) => s.togglePluginEnabled)
  const confirmDeleteLib = useSymbolBrowserStore((s) => s.confirmDeleteLib)
  const selectPage = useWorkbenchStore((s) => s.selectPage)

  const pasteTargets = useMemo(() => {
    if (!activeLib) return libraries
    return libraries.filter((lib) => lib.component_library_id === activeLib)
  }, [libraries, activeLib])

  const classifyResult = classification.result

  return (
    <>
      <div id="toast" className={toast ? 'show' : ''}>{toast}</div>
      <EditRefreshNotice
        editRefresh={editRefresh}
        retryEditRefresh={retryEditRefresh}
        dismissEditRefresh={dismissEditRefresh}
      />
      <ImportingModal onDone={() => { void loadLibraries(); void refreshSymbols(); void loadStatus() }} />
      {duplicateScanOpen && (
        <DuplicateScanModal
          onClose={() => setDuplicateScanOpen(false)}
          onLocate={locateDuplicate}
          packages={compLibraries}
          libraries={libraries}
          activePackageId={settings.active_component_library ?? activeLib}
          status={status}
        />
      )}
      {classification.scopeOpen && <ClassifyScopeModalHost />}
      {classifyResult && (
        <ClassifyResultModal
          result={classifyResult}
          refresh={classification.refresh ?? undefined}
          busy={classification.busy}
          typeMap={typeMap}
          onRetryRefresh={() => refreshClassifyViews()}
          onViewUnclassified={() => {
            if (!classification.canClose) return
            const targetScope = classifyResult.scopeParams || {}
            if (closeClassifyResult()) viewUnclassifiedInScope(targetScope)
          }}
          onLocateSymbol={async (row) => {
            if (!row.symbol_id || classification.busy) return
            const ownerPkgId = row.component_library_id
              ?? (row.library_id ? libraries.find((lib) => lib.id === row.library_id)?.component_library_id : undefined)
              ?? classifyResult.scopeParams?.component_library_id
              ?? ''
            await locateSymbol({
              symbolId: row.symbol_id,
              libraryId: row.library_id || '',
              componentLibraryId: ownerPkgId,
            })
            closeClassifyResult()
          }}
          onClose={() => { closeClassifyResult() }}
        />
      )}
      {autoMatchOpen && (
        <AutoFootprintMatchModal
          packages={compLibraries}
          libraries={libraries}
          activePackageId={settings.active_component_library ?? activeLib}
          activeLibraryId={targetLib}
          onClose={() => setAutoMatchOpen(false)}
          onApplied={() => { void refreshSymbols(); void loadStatus(); void loadIssues() }}
          onOpenRules={() => { setAutoMatchOpen(false); selectPage(CENTER_FOOTPRINT_MATCHING) }}
        />
      )}
      {pasteIntent && (
        <PasteTargetDialog
          intent={pasteIntent}
          libraries={pasteTargets}
          initialTargetId={targetLib || selected?.library_id || pasteTargets[0]?.id || ''}
          onClose={() => setPasteIntent(null)}
          onBeforeCommit={beforePasteCommit}
          onCommitted={onPasteCommitted}
        />
      )}
      {pluginsOpen && (
        <PluginsModal
          plugins={plugins}
          loadPlugins={loadPlugins}
          settings={settings}
          workspaceId={activeLib}
          onClose={() => setPluginsOpen(false)}
          onTogglePlugin={togglePluginEnabled}
        />
      )}
      {confirm.open && (
        <ConfirmDialog
          {...confirm}
          title={confirm.title || t('confirm.title')}
          confirmLabel={confirm.confirmLabel || t('confirm.ok')}
          cancelLabel={t('confirm.cancel')}
          onConfirm={() => resolveConfirm(true)}
          onCancel={() => resolveConfirm(false)}
        />
      )}
      {pendingDeleteLib && (
        <DeleteLibraryModal
          request={pendingDeleteLib}
          onClose={() => setPendingDeleteLib(null)}
          onConfirm={confirmDeleteLib}
        />
      )}
    </>
  )
}
