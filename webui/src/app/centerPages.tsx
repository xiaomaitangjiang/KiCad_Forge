import { useSettingsQuery, useCompLibrariesQuery, useLibrariesQuery, usePluginsQuery, useComponentTypesQuery, useTypeMap } from '../queries/useWorkspaceQueries.ts'
import { useShallow } from 'zustand/react/shallow'
import { useCallback, useMemo } from 'react'
import { useTranslation } from 'react-i18next'
import { asApiError } from '../api.ts'
import { mergeUnclassifiedTypeCounts } from '../lib/typeMetadata.ts'
import { symbolTypeScope } from '../models/symbol-pages.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { PluginEntry } from '../plugin-host/slot-host.ts'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import { SettingsModal, TypeModal } from '../components/Modals.ts'
import TypeMatchingModal from '../components/TypeMatchingModal.tsx'
import FootprintMatchingRulesModal from '../components/FootprintMatchingRulesModal.tsx'
import SymbolsPage from '../components/SymbolsPage.tsx'
import CenterGroups from '../workbench/CenterGroups.tsx'
import {
  CENTER_FOOTPRINT_MATCHING,
  CENTER_HOME,
  CENTER_MATCHING,
  CENTER_SETTINGS,
  CENTER_TYPES,
} from '../workbench/center-tree.ts'
import { openConfirm, useDialogStore } from '../stores/dialogStore.ts'
import { domainEngines, useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { buildCenterView, useWorkbenchStore } from '../stores/workbenchStore.ts'
import { deriveActiveFilters, deriveLibraryStats } from './selectors.ts'


function useCenterActions() {
  return useWorkbenchStore(useShallow(s => ({ close: s.closePage, select: s.selectPage })))
}

function LibraryCounts() {
  const { t, i18n } = useTranslation()
  const status = useSymbolBrowserStore(s => s.status)
  const { libraryStatsText, libraryStatsNotice } = deriveLibraryStats(status, i18n.language, t)
  return (
      <span className="center-heading-meta" data-testid="center-library-counts"
        title={libraryStatsNotice || undefined}
        aria-label={`${t('sidebar.allSymbols')}: ${libraryStatsText}`}>
        {libraryStatsText}
      </span>
    )
}

function SettingsCenterPage() {
  const center = useCenterActions()
  const setPendingDeleteLib = useDialogStore(s => s.setPendingDeleteLib)
  const wb = useWorkbenchStore(useShallow(s => ({
    dark: s.dark,
    toggleDark: s.toggleDark,
  })))
  const settings = useSettingsQuery()
  const compLibraries = useCompLibrariesQuery()
  const plugins = usePluginsQuery()
  const {
    setSettings, loadCompLibraries,
    refreshSymbols, loadLibraries, loadStatus, activeWorkspaceId: activeLib,
    loadPlugins, togglePluginEnabled, reloadCompTypes,
  } = useSymbolBrowserStore(useShallow(s => ({
    setSettings: s.setSettings,
    loadCompLibraries: s.loadCompLibraries,
    refreshSymbols: s.refreshSymbols,
    loadLibraries: s.loadLibraries,
    loadStatus: s.loadStatus,
    activeWorkspaceId: s.activeWorkspaceId,
    loadPlugins: s.loadPlugins,
    togglePluginEnabled: s.togglePluginEnabled,
    reloadCompTypes: s.reloadCompTypes,
  })))
  return (
    <SettingsModal inline
      settings={settings} setSettings={setSettings}
      compLibraries={compLibraries} loadCompLibraries={loadCompLibraries}
      onClose={() => center.close(CENTER_SETTINGS)}
      refreshSymbols={refreshSymbols} loadLibraries={loadLibraries} loadStatus={loadStatus}
      showConfirm={openConfirm} onRequestDelete={setPendingDeleteLib}
      workspaceId={activeLib} dark={wb.dark} onToggleTheme={wb.toggleDark}
      plugins={plugins} loadPlugins={loadPlugins} onTogglePlugin={togglePluginEnabled}
      onOpenTool={(tool) => {
        const tools: Record<string, () => void> = {
          compTypes: () => { void reloadCompTypes(); center.select(CENTER_TYPES) },
          footprintMatching: () => { center.select(CENTER_FOOTPRINT_MATCHING) },
        }
        tools[tool]?.()
      }} />
  )
}

function TypesCenterPage() {
  const { t } = useTranslation()
  const center = useCenterActions()
  const compTypes = useComponentTypesQuery()
  const {
    compTypesLoading, compTypesError, compTypesStale,
    compTypesLoaded, reloadCompTypes, openClassify, saveComponentType,
    removeComponentType,
  } = useSymbolBrowserStore(useShallow(s => ({
    compTypesLoading: s.compTypesLoading,
    compTypesError: s.compTypesError,
    compTypesStale: s.compTypesStale,
    compTypesLoaded: s.compTypesLoaded,
    reloadCompTypes: s.reloadCompTypes,
    openClassify: s.openClassify,
    saveComponentType: s.saveComponentType,
    removeComponentType: s.removeComponentType,
  })))
  return (
    <TypeModal inline title={t('types.componentTypes')} items={compTypes}
      onClose={() => center.close(CENTER_TYPES)}
      loading={compTypesLoading} loadError={compTypesError} stale={compTypesStale}
      onRetryLoad={reloadCompTypes} canWrite={compTypesLoaded && !compTypesStale && !compTypesError}
      onOpenMatching={() => center.select(CENTER_MATCHING)}
      onClassify={openClassify}
      onSave={saveComponentType} onRemove={removeComponentType} />
  )
}

function MatchingCenterPage() {
  const center = useCenterActions()
  const typeMap = useTypeMap()
  const compTypes = useComponentTypesQuery()
  const compLibraries = useCompLibrariesQuery()
  const libraries = useLibrariesQuery()
  const { status, activeWorkspaceId: activeLib } = useSymbolBrowserStore(useShallow(s => ({
    status: s.status,
    activeWorkspaceId: s.activeWorkspaceId,
  })))
  return (
    <TypeMatchingModal inline open types={compTypes} typeMap={typeMap}
      onClose={() => center.close(CENTER_MATCHING)}
      onRefreshCommitted={(r, p, rs) => domainEngines.matchingRefresh.refreshMatchingViews(r, p, rs)}
      status={status}
      beginWrite={() => domainEngines.matchingRefresh.beginMatchingWrite()}
      endWrite={() => domainEngines.matchingRefresh.endMatchingWrite()}
      packages={compLibraries} libraries={libraries} activePackageId={activeLib} />
  )
}

function FootprintMatchingCenterPage() {
  const center = useCenterActions()

  const { runAutoMatch } = useSymbolBrowserStore(useShallow(s => ({
    runAutoMatch: s.runAutoMatch,
  })))
  return (
    <FootprintMatchingRulesModal inline
      onClose={() => center.close(CENTER_FOOTPRINT_MATCHING)}
      onOpenAutoMatch={runAutoMatch} />
  )
}

function HomeCenterPage() {
  const { t } = useTranslation()
  const pendingCut = useDialogStore(s => s.pendingCut)
  const compact = useWorkbenchStore(s => s.layout.compactRows)
  const libraries = useLibrariesQuery()
  const typeMap = useTypeMap()
  const {
    browserSnap, status,
    scrollRequest, activeWorkspaceId: activeLib, setSearch, loadSymbols,
    refreshSymbols, selectSymbol, clearSymbolSelection, setSortBy,
    setSortDir, toggleSort, selectAllSymbols, selectType,
    selectIssueType, openSettings, clearTypeFilter, clearIssueFilter,
    clearLibraryFilter, clearSearch,
  } = useSymbolBrowserStore(useShallow(s => ({
    browserSnap: s.browserSnap,
    status: s.status,
    scrollRequest: s.scrollRequest,
    activeWorkspaceId: s.activeWorkspaceId,
    setSearch: s.setSearch,
    loadSymbols: s.loadSymbols,
    refreshSymbols: s.refreshSymbols,
    selectSymbol: s.selectSymbol,
    clearSymbolSelection: s.clearSymbolSelection,
    setSortBy: s.setSortBy,
    setSortDir: s.setSortDir,
    toggleSort: s.toggleSort,
    selectAllSymbols: s.selectAllSymbols,
    selectType: s.selectType,
    selectIssueType: s.selectIssueType,
    openSettings: s.openSettings,
    clearTypeFilter: s.clearTypeFilter,
    clearIssueFilter: s.clearIssueFilter,
    clearLibraryFilter: s.clearLibraryFilter,
    clearSearch: s.clearSearch,
  })))
  const { page: symbolPage, query, selection, rows: symbols, shown } = browserSnap
  const { q: search, library: targetLib, type_id: filter, issue_type: issueType, sort_by: sortBy, sort_dir: sortDir } = query
  const issueFilter = Boolean(issueType && issueType !== 'ok')
  const symbolsError = symbolPage.error ? asApiError(symbolPage.error) : null
  const symbolsLoading = symbolPage.loading || (symbolPage.total === null && !symbolsError)
  const resultTotal = symbolPage.total ?? 0
  const sidebarTypeScope = symbolTypeScope(query)
  const typeList = useMemo(
    () => mergeUnclassifiedTypeCounts(symbolPage.sidebarTypeScope === sidebarTypeScope ? symbolPage.sidebarTypeCounts : null),
    [sidebarTypeScope, symbolPage.sidebarTypeScope, symbolPage.sidebarTypeCounts],
  )
  const libraryNames = useMemo(() => {
    const map: Record<string, string> = {}
    libraries.forEach((lib) => { map[lib.id] = lib.name })
    return map
  }, [libraries])
  const activeFilters = useMemo(
    () => deriveActiveFilters({
      filter, issueType, targetLib, typeList, typeMap, libraryNames, t,
      clearTypeFilter, clearIssueFilter, clearLibraryFilter,
    }),
    [filter, issueType, targetLib, typeList, typeMap, libraryNames, t, clearTypeFilter, clearIssueFilter, clearLibraryFilter],
  )
  return (
    <SymbolsPage
      toolbar={{
        workspaceId: activeLib, status, search, setSearch, loadSymbols,
        onSearch: (q) => loadSymbols(q, domainEngines.browser.getSnapshot().query.library),
        typeId: filter, typeList, typeMap, onSelectType: selectType,
        issueType, onSelectIssueType: selectIssueType,
        sortBy, sortDir, onSortByChange: setSortBy, onSortDirChange: setSortDir,
        activeFilters, onClearAllFilters: selectAllSymbols,
      }}
      table={{
        symbols: shown ? symbols : [], selection, onSelect: selectSymbol, onClearSelection: clearSymbolSelection,
        pagination: {
          ...symbolPage, total: shown ? resultTotal : 0,
          rowAt: domainEngines.browser.pages.rowAt,
          loadWindow: shown ? domainEngines.browser.pages.loadWindow : undefined,
        },
        filter, issueFilter: Boolean(issueFilter || issueType), hasLibraryFilter: Boolean(targetLib), search,
        sortBy, sortDir, onToggleSort: toggleSort,
        compact: compact,
        typeMap, workspaceId: activeLib, libraryNames,
        pendingCutIds: pendingCut ? new Set(pendingCut.ids) : undefined,
        loading: symbolsLoading || !shown, error: shown ? symbolsError : null, onRetry: refreshSymbols,
        onOpenSettings: openSettings,
        onClearFilters: selectAllSymbols,
        onClearSearch: clearSearch,
        scrollRequest,
      }}
    />
  )
}

export default function AppCenterGroups() {
  const { t } = useTranslation()
  const center = useWorkbenchStore(useShallow(buildCenterView))
  const viewEntries = usePluginEntries('app.view')

  const centerPageLabels = useMemo<Record<string, string>>(() => ({
    [CENTER_SETTINGS]: t('settings.title'),
    [CENTER_TYPES]: t('types.componentTypes'),
    [CENTER_MATCHING]: t('matching.title'),
    [CENTER_FOOTPRINT_MATCHING]: t('settings.footprintMatching'),
  }), [t])

  const tabFor = useCallback((key: string) => {
    if (key === CENTER_HOME) return { id: key, label: t('sidebar.allSymbols'), closable: true }
    if (key.startsWith('view:')) {
      const viewId = key.slice(5)
      const entry = viewEntries.find((item) => item.options.id === viewId)
      return { id: key, label: entry?.options?.label || viewId, closable: true }
    }
    return { id: key, label: centerPageLabels[key] || key, closable: true }
  }, [centerPageLabels, t, viewEntries])

  const breadcrumbFor = useCallback((active: string | null) => {
    const workspace = { label: t('sidebar.workspaceTitle'), page: CENTER_HOME }
    const settingsCrumb = { label: t('settings.title'), page: CENTER_SETTINGS }
    const typesCrumb = { label: t('types.componentTypes'), page: CENTER_TYPES }
    const matchingCrumb = { label: t('matching.title'), page: CENTER_MATCHING }
    const fpMatchingCrumb = { label: t('settings.footprintMatching'), page: CENTER_FOOTPRINT_MATCHING }
    if (!active) return [workspace]
    if (active === CENTER_SETTINGS) return [workspace, settingsCrumb]
    if (active === CENTER_TYPES) return [workspace, settingsCrumb, typesCrumb]
    if (active === CENTER_MATCHING) return [workspace, settingsCrumb, typesCrumb, matchingCrumb]
    if (active === CENTER_FOOTPRINT_MATCHING) return [workspace, settingsCrumb, fpMatchingCrumb]
    const tab = tabFor(active)
    return tab?.label ? [workspace, { label: tab.label, page: active }] : [workspace]
  }, [t, tabFor])

  const breadcrumbTrailingFor = (active: string | null) => active === CENTER_HOME ? <LibraryCounts /> : null
  const renderCenterPage = (key: string) => {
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
    if (key === CENTER_SETTINGS) return <SettingsCenterPage />
    if (key === CENTER_TYPES) return <TypesCenterPage />
    if (key === CENTER_MATCHING) return <MatchingCenterPage />
    if (key === CENTER_FOOTPRINT_MATCHING) return <FootprintMatchingCenterPage />
    return <HomeCenterPage />
  }

  return (
    <CenterGroups
      center={center}
      tabFor={tabFor}
      breadcrumbFor={breadcrumbFor}
      breadcrumbTrailingFor={breadcrumbTrailingFor}
      renderPage={renderCenterPage}
    />
  )
}
