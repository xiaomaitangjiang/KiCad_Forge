import { useCallback, useMemo } from 'react'
import { useTranslation } from 'react-i18next'
import { CENTER_HOME, CENTER_SETTINGS, CENTER_TYPES, CENTER_MATCHING, CENTER_FOOTPRINT_MATCHING } from '../workbench/useCenterNavigation.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { PluginEntry } from '../plugin-host/slot-host.ts'

import { SettingsModal, TypeModal } from '../components/Modals.ts'
import TypeMatchingModal from '../components/TypeMatchingModal.tsx'
import FootprintMatchingRulesModal from '../components/FootprintMatchingRulesModal.tsx'
import SymbolsPage from '../components/SymbolsPage.tsx'
import type { useWorkspaceNavigation } from './useWorkspaceNavigation.ts'
import type { useLibraryActions } from './useLibraryActions.ts'
import type { useMatchingRefresh } from '../hooks/useMatchingRefresh.ts'
import type { useObjectEditing } from '../hooks/useObjectEditing.ts'
import type { useClassification } from '../hooks/useClassification.ts'
import type { AppData } from './useAppData.ts'

interface Options {
  data: AppData
  navigation: ReturnType<typeof useWorkspaceNavigation>
  actions: ReturnType<typeof useLibraryActions>
  matching: ReturnType<typeof useMatchingRefresh>
  pendingCut: ReturnType<typeof useObjectEditing>['pendingCut']
  openClassify: ReturnType<typeof useClassification>['openClassify']
  libraryStatsText: string
  libraryStatsNotice: string
  dark: boolean
  toggleDark(): void
  toastMsg(message: string): void
}

export function useCenterPages({ data, navigation, actions, matching, pendingCut, openClassify,
  libraryStatsText, libraryStatsNotice, dark, toggleDark, toastMsg }: Options) {
  const { center, viewEntries, activeLib, workbench } = data
  const { settings, setSettings } = data.config
  const { compLibraries, loadCompLibraries } = data.packages
  const { libraries, loadLibraries } = data.library
  const { status, loadStatus } = data.counts
  const { loadPlugins } = data.extensions
  const { types: compTypes, typeMap, loading: compTypesLoading, error: compTypesError, stale: compTypesStale,
    reload: loadCompTypes, canWrite: compTypesWritable } = data.types
  const { refreshSymbols, browser, search, setSearch, loadSymbols, shown, symbols, selection, selectSymbol,
    clearSymbolSelection, symbolPage, resultTotal, symbolPages, filter, issueFilter, issueType,
    sortBy, sortDir, setSortBy, setSortDir, toggleSort, targetLib, symbolsLoading,
    symbolsError, scrollRequest } = data.list
  const { activeFilters, selectAllSymbols, selectType, selectIssueType, typeList, libraryNames,
    openSettings, clearSearch, runAutoMatch } = navigation
  const { showConfirm, setPendingDeleteLib, saveComponentType, removeComponentType,
    togglePluginEnabled } = actions
  const { refreshMatchingViews, beginMatchingWrite, endMatchingWrite } = matching
  const { t } = useTranslation()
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
  // 内建页有固定父链：设置 → 元件类型 → 匹配规则；设置 → 封装匹配。
  const breadcrumbFor = useCallback((active: string | null) => {
    const workspace = { label: t('sidebar.workspaceTitle'), page: CENTER_HOME }
    const settings = { label: t('settings.title'), page: CENTER_SETTINGS }
    const types = { label: t('types.componentTypes'), page: CENTER_TYPES }
    const matching = { label: t('matching.title'), page: CENTER_MATCHING }
    const footprintMatching = { label: t('settings.footprintMatching'), page: CENTER_FOOTPRINT_MATCHING }
    if (!active) return [workspace]
    if (active === CENTER_SETTINGS) return [workspace, settings]
    if (active === CENTER_TYPES) return [workspace, settings, types]
    if (active === CENTER_MATCHING) return [workspace, settings, types, matching]
    if (active === CENTER_FOOTPRINT_MATCHING) return [workspace, settings, footprintMatching]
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

  // 页面只按身份渲染；分组容器负责把每组的全部页面 keep-alive，切组/切页不丢内部状态。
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
      <SettingsModal inline {...{settings, setSettings, compLibraries, loadCompLibraries,
        onClose: () => center.close(CENTER_SETTINGS), refreshSymbols, loadLibraries, loadStatus, toastMsg, showConfirm,
        onRequestDelete: setPendingDeleteLib, workspaceId: activeLib, dark, onToggleTheme: toggleDark,
        plugins: data.extensions.plugins, loadPlugins, onTogglePlugin: togglePluginEnabled,
        onOpenTool: (tool) => { const tools: Record<string, () => void> = {
          compTypes: () => { loadCompTypes(); center.select(CENTER_TYPES) },
          footprintMatching: () => { center.select(CENTER_FOOTPRINT_MATCHING) },
        }; tools[tool]?.() }}} />
    )
    if (key === CENTER_TYPES) return (
      <TypeModal inline title={t('types.componentTypes')} items={compTypes}
        onClose={() => center.close(CENTER_TYPES)}
        loading={compTypesLoading} loadError={compTypesError} stale={compTypesStale}
        onRetryLoad={loadCompTypes} canWrite={compTypesWritable}
        onOpenMatching={() => center.select(CENTER_MATCHING)}
        onClassify={openClassify}
        onSave={saveComponentType} onRemove={removeComponentType} />
    )
    if (key === CENTER_MATCHING) return (
      <TypeMatchingModal inline open types={compTypes} typeMap={typeMap}
        onClose={() => center.close(CENTER_MATCHING)}
        onRefreshCommitted={refreshMatchingViews} status={status}
        beginWrite={beginMatchingWrite} endWrite={endMatchingWrite}
        packages={compLibraries} libraries={libraries} activePackageId={activeLib} />
    )
    if (key === CENTER_FOOTPRINT_MATCHING) return (
      <FootprintMatchingRulesModal inline
        onClose={() => center.close(CENTER_FOOTPRINT_MATCHING)}
        onOpenAutoMatch={runAutoMatch}
        toastMsg={toastMsg} />
    )
    return (
      <SymbolsPage toolbar={{
        workspaceId: activeLib, status, search, setSearch, loadSymbols,
        onSearch: (q) => loadSymbols(q, browser.getSnapshot().query.library),
        typeId: filter,
        typeList,
        typeMap,
        onSelectType: selectType,
        issueType,
        onSelectIssueType: selectIssueType,
        sortBy,
        sortDir,
        onSortByChange: setSortBy,
        onSortDirChange: setSortDir,
        activeFilters, onClearAllFilters: selectAllSymbols,
      }} table={{
        symbols: shown ? symbols : [], selection, onSelect: selectSymbol, onClearSelection: clearSymbolSelection,
        pagination: { ...symbolPage, total: shown ? resultTotal : 0,
          rowAt: symbolPages.rowAt, loadWindow: shown ? symbolPages.loadWindow : undefined },
        filter, issueFilter: Boolean(issueFilter || issueType), hasLibraryFilter: Boolean(targetLib), search,
        sortBy, sortDir, onToggleSort: toggleSort,
        compact: Boolean(workbench.layout.compactRows),
        typeMap, workspaceId: activeLib, libraryNames,
        pendingCutIds: pendingCut ? new Set(pendingCut.ids) : undefined,
        loading: symbolsLoading || !shown, error: shown ? symbolsError : null, onRetry: refreshSymbols,
        onOpenSettings: openSettings,
        onClearFilters: selectAllSymbols,
        onClearSearch: clearSearch,
        scrollRequest,
      }} />
    )
  }
  return { tabFor, breadcrumbFor, breadcrumbTrailingFor, renderCenterPage }
}
