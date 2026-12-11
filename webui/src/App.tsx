import { useTranslation } from 'react-i18next'
import { useObjectEditing } from './hooks/useObjectEditing.ts'
import EscapeCutClearer from './editing/EscapeCutClearer.tsx'
import AppStatusBar from './app/AppStatusBar.tsx'
import { useCenterPages } from './app/centerPages.tsx'
import { useClassification } from './hooks/useClassification.ts'
import PluginModal from './app/PluginModal.tsx'
import { useToast } from './hooks/useToast.ts'
import { useDarkMode } from './hooks/useDarkMode.ts'
import { useSymbolScope } from './hooks/useSymbolScope.ts'
import TopBar from './components/TopBar.tsx'
import Workbench from './workbench/Workbench.tsx'
import { CENTER_HOME, CENTER_TYPES, CENTER_FOOTPRINT_MATCHING } from './workbench/useCenterNavigation.ts'
import { OverlayProvider } from './workbench/overlay.tsx'
import CenterGroups from './workbench/CenterGroups.tsx'
import Inspector from './components/Inspector.tsx'
import AppModalHost from './app/AppModalHost.tsx'
import { appPluginRuntime } from './plugin-host/app-host.ts'
import { useMatchingRefresh } from './hooks/useMatchingRefresh.ts'
import { useAppData } from './app/useAppData.ts'
import { useAppBootstrap } from './app/useAppBootstrap.ts'
import { useLibraryActions } from './app/useLibraryActions.ts'
import { useWorkspaceNavigation } from './app/useWorkspaceNavigation.ts'
import './App.css'
import './ui/controls.css'
import './plugin-slots.css'

appPluginRuntime.setPluginModal?.(PluginModal)

export default function App() {
  const { t } = useTranslation()
  const { toast, toastMsg } = useToast()
  const { dark, toggleDark } = useDarkMode()
  const data = useAppData(toastMsg)
  const { status, loadStatus, loadStatusTracked } = data.counts
  const { libraries, loadLibraries, loadLibrariesTracked } = data.library
  const { plugins } = data.extensions
  const { issues } = data.problems
  const { settings } = data.config
  const { compLibraries } = data.packages
  const { typeMap } = data.types
  const { browser, editCoordinator, selection, selected, targetLib, filter, issueFilter, symbolsError,
    resultTotal, workspaceTotal, clearSymbolSelection, refreshSymbols, scrollToSymbol } = data.list
  const { center, workbench, activeLib, viewEntries, sidebarActivities, taskSnapshot, librariesError } = data
  const editing = useObjectEditing({ editCoordinator, browser, homeActive: center.active === CENTER_HOME,
    loadLibrariesTracked, loadStatusTracked, scrollToSymbol, toastMsg })
  const { pendingCut, clearPendingCut, pasteIntent, closePaste, beforePasteCommit, onPasteCommitted,
    editRefresh, retryEditRefresh, dismissEditRefresh } = editing
  const matching = useMatchingRefresh(browser, data.counts, data.library, editing.editWrites)
  const { refreshMatchingViews, beginMatchingWrite, endMatchingWrite } = matching
  const { loading, formattedSymbolTotal, libraryStatsText, libraryStatsNotice } = useAppBootstrap(data, matching, toastMsg)
  const navigation = useWorkspaceNavigation(data, toastMsg)
  const { openPluginView, pasteTargets, switchWorkspace, selectLibrary, showDuplicateScan, setShowDuplicateScan,
    locateSymbol, locateDuplicate, showAutoMatch, setShowAutoMatch, selectAllSymbols, selectIssues, selectType,
    selectUnclassified, viewUnclassifiedInScope,
    openSettings, sidebarTypeScope, typeList, unclassifiedCount, libraryNames, bottomProblems, totalProblemsCount,
    checkCorrespondence, selectProblem, filterProblemsInList, runAutoMatch } = navigation
  const actions = useLibraryActions(data, editing, toastMsg)
  const { showPlugins, setShowPlugins, pendingDeleteLib, setPendingDeleteLib, confirmState, handleConfirmYes,
    handleConfirmNo, confirmDeleteLib, deleteSymbol, requestDeleteLibrary, togglePluginEnabled } = actions
  const classifyScope = useSymbolScope(compLibraries, libraries, settings.active_component_library ?? activeLib, t, targetLib)
  const { classifyResult, showClassifyScope, classifyRefresh, classifyBusy, canCloseClassifyResult,
    openClassify, closeClassifyScope, closeClassifyResult, classify, refreshClassifyViews } =
    useClassification({ classifyScope, refreshMatchingViews, status, beginMatchingWrite, endMatchingWrite, toastMsg })
  const pages = useCenterPages({ data, navigation, actions, matching, pendingCut, openClassify,
    libraryStatsText, libraryStatsNotice, dark, toggleDark, toastMsg })

  return (
    <OverlayProvider>
      <div className={dark ? 'app dark' : 'app'}>
        <div id="app-modal-root" />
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
              issuesCount: issues.length,
              onSelectAll: selectAllSymbols, onSelectIssues: selectIssues,
            },
            types: { items: typeList, scopeKey: sidebarTypeScope, metadata: typeMap, selectedId: filter,
              unclassifiedCount, onSelect: selectType, onSelectUnclassified: selectUnclassified, onClassify: openClassify,
              onOpenTypes: () => { data.types.reload(); center.select(CENTER_TYPES) } },
            libraries: { items: libraries, workspaceId: activeLib, selectedId: targetLib,
                         onSelect: selectLibrary, onDeleteRequest: requestDeleteLibrary },
            views: { items: viewEntries, selectedId: center.active ?? undefined, onSelect: center.selectView,
                     onOpenPlugin: openPluginView },
          }}
          main={(
            <CenterGroups center={center} tabFor={pages.tabFor} breadcrumbFor={pages.breadcrumbFor}
              breadcrumbTrailingFor={pages.breadcrumbTrailingFor} renderPage={pages.renderCenterPage} />
          )}
          inspector={<Inspector {...{
            selected, selectionCount: selection.ids.length, onClearSelection: clearSymbolSelection,
            onDeleteSymbol: deleteSymbol, onRefresh: refreshSymbols, toastMsg, typeMap, workspaceId: activeLib, libraryNames,
          }} />}
          bottomTasks={taskSnapshot.tasks}
          bottomProblems={bottomProblems}
          bottomProblemsTotal={totalProblemsCount}
          onSelectProblem={selectProblem}
          onRecheckProblems={checkCorrespondence}
          onFilterProblemsInList={filterProblemsInList}
          statusbar={(
            <AppStatusBar {...{ resultTotal, workspaceTotal, totalProblemsCount, clearSymbolSelection,
              autoMatch: runAutoMatch, showDuplicates: () => setShowDuplicateScan(true), checkCorrespondence }}
              selectionCount={selection.ids.length} taskCount={taskSnapshot.tasks.length}
              openBottomPanel={workbench.openBottomPanel} errorMessage={(symbolsError || librariesError)?.message} />
          )}
        />
      </div>

      <AppModalHost toast={toast} notice={{ editRefresh, retryEditRefresh, dismissEditRefresh }}
        onImportDone={() => { loadLibraries(); refreshSymbols(); loadStatus() }}
        duplicates={showDuplicateScan ? { onClose: () => setShowDuplicateScan(false),
          onLocate: locateDuplicate, packages: compLibraries, libraries,
          activePackageId: settings.active_component_library ?? activeLib, status } : null}
        scope={showClassifyScope ? { model: classifyScope, onStart: classify,
          onViewUnclassified: scopeParams => { closeClassifyScope(); viewUnclassifiedInScope(scopeParams) },
          onClose: closeClassifyScope } : null}
        classification={classifyResult && { result: classifyResult, refresh: classifyRefresh ?? undefined,
          busy: classifyBusy, typeMap,
          onRetryRefresh: () => refreshClassifyViews(),
          onViewUnclassified: () => {
            if (!canCloseClassifyResult) return
            const targetScope = classifyResult.scopeParams || {}
            if (closeClassifyResult()) viewUnclassifiedInScope(targetScope)
          },
          onLocateSymbol: async row => {
            if (!row.symbol_id || classifyBusy) return
            const ownerPkgId = row.component_library_id
              ?? (row.library_id ? libraries.find(lib => lib.id === row.library_id)?.component_library_id : undefined)
              ?? classifyResult.scopeParams?.component_library_id
              ?? ''
            await locateSymbol({
              symbolId: row.symbol_id,
              libraryId: row.library_id || '',
              componentLibraryId: ownerPkgId,
            })
            closeClassifyResult()
          },
          onClose: () => { closeClassifyResult() } }}
        autoMatch={showAutoMatch ? {
          packages: compLibraries,
          libraries,
          activePackageId: settings.active_component_library ?? activeLib,
          activeLibraryId: targetLib,
          onClose: () => setShowAutoMatch(false),
          onApplied: () => { void refreshSymbols(); void loadStatus(); void data.problems.loadIssues() },
          onOpenRules: () => { setShowAutoMatch(false); center.select(CENTER_FOOTPRINT_MATCHING) },
          toastMsg,
        } : null}
        paste={pasteIntent && { intent: pasteIntent, libraries: pasteTargets,
          initialTargetId: targetLib || selected?.library_id || pasteTargets[0]?.id || '',
          onClose: closePaste,
          onBeforeCommit: beforePasteCommit,
          onCommitted: onPasteCommitted }}
        plugins={showPlugins ? { plugins, loadPlugins: data.extensions.loadPlugins,
          settings, workspaceId: activeLib,
          onClose: () => setShowPlugins(false), onTogglePlugin: togglePluginEnabled } : null}
        confirm={confirmState.open ? { ...confirmState, title: confirmState.title || t('confirm.title'),
          confirmLabel: confirmState.confirmLabel || t('confirm.ok'), cancelLabel: t('confirm.cancel'),
          onConfirm: handleConfirmYes, onCancel: handleConfirmNo } : null}
        deleteLibrary={pendingDeleteLib && { request: pendingDeleteLib,
          onClose: () => setPendingDeleteLib(null), onConfirm: confirmDeleteLib }} />
      </div>
    </OverlayProvider>
  )
}
