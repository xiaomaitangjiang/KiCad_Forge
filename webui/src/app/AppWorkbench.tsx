import { useTypeMap, useCompLibrariesQuery, useLibrariesQuery, useIssuesQuery } from '../queries/useWorkspaceQueries.ts'
import { useShallow } from 'zustand/react/shallow'
import { useCallback, useMemo, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { asApiError } from '../api.ts'
import { isUnclassifiedTypeId, mergeUnclassifiedTypeCounts } from '../lib/typeMetadata.ts'
import { symbolTypeScope } from '../models/symbol-pages.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { taskOverview } from '../plugin-host/task-overview.ts'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import Workbench from '../workbench/Workbench.tsx'
import { CENTER_HOME, CENTER_TYPES } from '../workbench/center-tree.ts'
import { useDialogStore } from '../stores/dialogStore.ts'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'
import AppCenterGroups from './centerPages.tsx'
import AppInspector from './AppInspector.tsx'
import AppStatusBar from './AppStatusBar.tsx'
import { deriveBottomProblems, deriveLibraryStats } from './selectors.ts'

export default function AppWorkbench() {
  const { t, i18n } = useTranslation()
  const wb = useWorkbenchStore(useShallow(s => ({
    layout: s.layout,
    saveState: s.saveState,
    togglePrimarySidebar: s.togglePrimarySidebar,
    toggleAuxiliarySidebar: s.toggleAuxiliarySidebar,
    toggleBottomPanel: s.toggleBottomPanel,
    toggleCompactRows: s.toggleCompactRows,
    resetLayout: s.resetLayout,
    retrySave: s.retrySave,
    recovered: s.recovered,
    hydrated: s.hydrated,
    saveError: s.saveError,
    setPrimaryWidth: s.setPrimaryWidth,
    setAuxiliaryWidth: s.setAuxiliaryWidth,
    setBottomHeight: s.setBottomHeight,
    setPrimaryActiveView: s.setPrimaryActiveView,
    setBottomActiveView: s.setBottomActiveView,
    openBottomPanel: s.openBottomPanel,
    selectView: s.selectView,
    selectPage: s.selectPage,
    active: s.center.active,
  })))
  const sidebarActivities = usePluginEntries('sidebar.panel')
  const viewEntries = usePluginEntries('app.view')
  const taskSnapshot = useSyncExternalStore(taskOverview.subscribe, taskOverview.getSnapshot, taskOverview.getSnapshot)
  const setPendingDeleteLib = useDialogStore((s) => s.setPendingDeleteLib)

  const browserSnap = useSymbolBrowserStore((s) => s.browserSnap)
  const status = useSymbolBrowserStore((s) => s.status)
  const compLibraries = useCompLibrariesQuery()
  const libraries = useLibrariesQuery()
  const librariesError = useSymbolBrowserStore((s) => s.librariesError)
  const compTypesError = useSymbolBrowserStore((s) => s.compTypesError)
  const issues = useIssuesQuery(useSymbolBrowserStore(s => s.activeWorkspaceId))
  const typeMap = useTypeMap()
  const activeLib = useSymbolBrowserStore((s) => s.activeWorkspaceId)

  const switchWorkspace = useSymbolBrowserStore((s) => s.switchWorkspace)
  const selectAllSymbols = useSymbolBrowserStore((s) => s.selectAllSymbols)
  const selectIssues = useSymbolBrowserStore((s) => s.selectIssues)
  const selectType = useSymbolBrowserStore((s) => s.selectType)
  const selectUnclassified = useSymbolBrowserStore((s) => s.selectUnclassified)
  const openClassify = useSymbolBrowserStore((s) => s.openClassify)
  const reloadCompTypes = useSymbolBrowserStore((s) => s.reloadCompTypes)
  const selectLibrary = useSymbolBrowserStore((s) => s.selectLibrary)
  const openSettings = useSymbolBrowserStore((s) => s.openSettings)
  const selectProblem = useSymbolBrowserStore((s) => s.selectProblem)
  const checkCorrespondence = useSymbolBrowserStore((s) => s.checkCorrespondence)
  const filterProblemsInList = useSymbolBrowserStore((s) => s.filterProblemsInList)

  const { page: symbolPage, query } = browserSnap
  const { library: targetLib, type_id: filter, issue_type: issueType } = query
  const issueFilter = Boolean(issueType && issueType !== 'ok')
  const symbolsError = symbolPage.error ? asApiError(symbolPage.error) : null

  const { formattedSymbolTotal, libraryStatsNotice } = deriveLibraryStats(status, i18n.language, t)
  const sidebarTypeScope = symbolTypeScope(query)
  const typeList = useMemo(
    () => mergeUnclassifiedTypeCounts(symbolPage.sidebarTypeScope === sidebarTypeScope ? symbolPage.sidebarTypeCounts : null),
    [sidebarTypeScope, symbolPage.sidebarTypeScope, symbolPage.sidebarTypeCounts],
  )
  const unclassifiedCount = useMemo(
    () => typeList.reduce((total, [id, , count]) => total + (isUnclassifiedTypeId(id) ? count : 0), 0),
    [typeList],
  )
  const { bottomProblems, totalProblemsCount } = useMemo(
    () => deriveBottomProblems({ symbolsError, librariesError, compTypesError, issues, tasks: taskSnapshot.tasks }),
    [symbolsError, librariesError, compTypesError, issues, taskSnapshot.tasks],
  )

  const openPluginView = useCallback((localId: string) => {
    const entry = viewEntries.find((item) => item.contribution?.localId === localId)
    if (entry) wb.selectView(entry.options.id)
  }, [viewEntries, wb])

  const openTypesPage = useCallback(() => {
    void reloadCompTypes()
    wb.selectPage(CENTER_TYPES)
  }, [reloadCompTypes, wb])

  return (
    <Workbench
      controller={wb}
      activities={sidebarActivities}
      host={appPluginRuntime.host}
      onOpenSettings={openSettings}
      sidebarProps={{
        workspace: { items: compLibraries, selectedId: activeLib, onSelect: switchWorkspace },
        navigation: {
          activeAll: wb.active === CENTER_HOME && !filter && !issueFilter,
          activeIssues: wb.active === CENTER_HOME && issueFilter,
          allCount: formattedSymbolTotal,
          allCountTitle: libraryStatsNotice || undefined,
          allCountLabel: `${t('sidebar.allSymbols')}: ${formattedSymbolTotal}`,
          issuesCount: issues.length,
          onSelectAll: selectAllSymbols,
          onSelectIssues: selectIssues,
        },
        types: {
          items: typeList,
          scopeKey: sidebarTypeScope,
          metadata: typeMap,
          selectedId: filter,
          unclassifiedCount,
          onSelect: selectType,
          onSelectUnclassified: selectUnclassified,
          onClassify: openClassify,
          onOpenTypes: openTypesPage,
        },
        libraries: {
          items: libraries,
          workspaceId: activeLib,
          selectedId: targetLib,
          onSelect: selectLibrary,
          onDeleteRequest: setPendingDeleteLib,
        },
        views: {
          items: viewEntries,
          selectedId: wb.active ?? undefined,
          onSelect: wb.selectView,
          onOpenPlugin: openPluginView,
        },
      }}
      main={<AppCenterGroups />}
      inspector={<AppInspector />}
      bottomTasks={taskSnapshot.tasks}
      bottomProblems={bottomProblems}
      bottomProblemsTotal={totalProblemsCount}
      onSelectProblem={selectProblem}
      onRecheckProblems={checkCorrespondence}
      onFilterProblemsInList={filterProblemsInList}
      statusbar={<AppStatusBar />}
    />
  )
}
