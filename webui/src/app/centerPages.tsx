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

export default function AppCenterGroups() {
  const { t, i18n } = useTranslation()
  const wb = useWorkbenchStore()
  const center = useMemo(() => buildCenterView(wb), [wb])
  const viewEntries = usePluginEntries('app.view')
  const pendingCut = useDialogStore((s) => s.pendingCut)
  const setPendingDeleteLib = useDialogStore((s) => s.setPendingDeleteLib)

  const sb = useSymbolBrowserStore()
  const {
    browserSnap, status, settings, setSettings, compLibraries, loadCompLibraries,
    libraries, loadLibraries, loadStatus, plugins, loadPlugins,
    compTypes, typeMap, compTypesLoading, compTypesError, compTypesStale, compTypesLoaded,
    reloadCompTypes, scrollRequest, activeWorkspaceId: activeLib,
    setSearch, loadSymbols, refreshSymbols, selectSymbol, clearSymbolSelection,
    setSortBy, setSortDir, toggleSort, selectAllSymbols, selectType, selectIssueType,
    openSettings, clearTypeFilter, clearIssueFilter, clearLibraryFilter, clearSearch,
    runAutoMatch, openClassify, saveComponentType, removeComponentType, togglePluginEnabled,
  } = sb

  const { page: symbolPage, query, selection, rows: symbols, shown } = browserSnap
  const { q: search, library: targetLib, type_id: filter, issue_type: issueType, sort_by: sortBy, sort_dir: sortDir } = query
  const issueFilter = Boolean(issueType && issueType !== 'ok')
  const symbolsError = symbolPage.error ? asApiError(symbolPage.error) : null
  const symbolsLoading = symbolPage.loading || (symbolPage.total === null && !symbolsError)
  const resultTotal = symbolPage.total ?? 0
  const compTypesWritable = compTypesLoaded && !compTypesStale

  const { libraryStatsText, libraryStatsNotice } = deriveLibraryStats(status, i18n.language, t)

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

  const breadcrumbTrailingFor = useCallback((active: string | null) => {
    if (active !== CENTER_HOME) return null
    return (
      <span className="center-heading-meta" data-testid="center-library-counts"
        title={libraryStatsNotice || undefined}
        aria-label={`${t('sidebar.allSymbols')}: ${libraryStatsText}`}>
        {libraryStatsText}
      </span>
    )
  }, [libraryStatsNotice, libraryStatsText, t])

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
    if (key === CENTER_SETTINGS) return (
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
    if (key === CENTER_TYPES) return (
      <TypeModal inline title={t('types.componentTypes')} items={compTypes}
        onClose={() => center.close(CENTER_TYPES)}
        loading={compTypesLoading} loadError={compTypesError} stale={compTypesStale}
        onRetryLoad={reloadCompTypes} canWrite={compTypesWritable}
        onOpenMatching={() => center.select(CENTER_MATCHING)}
        onClassify={openClassify}
        onSave={saveComponentType} onRemove={removeComponentType} />
    )
    if (key === CENTER_MATCHING) return (
      <TypeMatchingModal inline open types={compTypes} typeMap={typeMap}
        onClose={() => center.close(CENTER_MATCHING)}
        onRefreshCommitted={(r, p, rs) => domainEngines.matchingRefresh.refreshMatchingViews(r, p, rs)}
        status={status}
        beginWrite={() => domainEngines.matchingRefresh.beginMatchingWrite()}
        endWrite={() => domainEngines.matchingRefresh.endMatchingWrite()}
        packages={compLibraries} libraries={libraries} activePackageId={activeLib} />
    )
    if (key === CENTER_FOOTPRINT_MATCHING) return (
      <FootprintMatchingRulesModal inline
        onClose={() => center.close(CENTER_FOOTPRINT_MATCHING)}
        onOpenAutoMatch={runAutoMatch} />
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
          compact: Boolean(wb.layout.compactRows),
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
