import { useCallback, useEffect, useRef, useState, useSyncExternalStore } from 'react'
import { asApiError } from '../api.ts'
import type { SymbolSortBy, SymbolSortDir } from '../models/symbol-response.ts'
import { useEditableSymbolBrowser } from '../hooks/useObjectEditing.ts'
import { useStatus, useLibraries, usePlugins, useIssues, useMatches, useSettings, useComponentLibraries } from '../hooks/useData.ts'
import { useComponentTypes } from '../hooks/useComponentTypes.ts'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import type SymbolsPage from '../components/SymbolsPage.tsx'
import { useCenterNavigation } from '../workbench/useCenterNavigation.ts'
import { useWorkbenchLayout } from '../workbench/useWorkbenchLayout.ts'
import { taskOverview } from '../plugin-host/task-overview.ts'
import { activeWorkspaceId } from './useWorkspaceNavigation.ts'

function useSymbolList(toastMsg: (message: string) => void) {
  const { browser, editCoordinator } = useEditableSymbolBrowser(toastMsg)
  const symbolPages = browser.pages
  const { page: symbolPage, query, selection, selected, rows: symbols,
    shown } = useSyncExternalStore(browser.subscribe, browser.getSnapshot, browser.getSnapshot)
  const { q: search, library: targetLib, type_id: filter, issue_type: issueType,
    sort_by: sortBy, sort_dir: sortDir } = query
  const issueFilter = Boolean(issueType && issueType !== 'ok')
  const symbolsError = symbolPage.error ? asApiError(symbolPage.error) : null
  const symbolsLoading = symbolPage.loading || (symbolPage.total === null && !symbolsError)
  const resultTotal = symbolPage.total ?? 0
  const workspaceTotal = symbolPage.facets?.workspace_total ?? resultTotal
  useEffect(() => browser.invalidate, [browser])
  const clearSymbolSelection = browser.clear
  const selectSymbol = browser.select
  const setSelection = browser.replaceSelection

  const [scrollRequest, setScrollRequest] = useState<React.ComponentProps<typeof SymbolsPage>['table']['scrollRequest'] | null>(null)
  const scrollSeqRef = useRef(0)
  const currentSymbolQuery = useCallback((q?: string, library?: string) => {
    const current = browser.getSnapshot().query
    return { ...current, q: q ?? current.q, library: library ?? current.library }
  }, [browser])
  const setSearch = useCallback((q: string) => browser.setQuery({ q }), [browser])
  const setTargetLib = useCallback((library: string) => browser.setQuery({ library }), [browser])
  const setFilter = useCallback((type_id: string) => browser.setQuery({ type_id }), [browser])
  const setIssueType = useCallback((issue_type: string) => browser.setQuery({ issue_type }), [browser])
  const setIssueFilter = useCallback((value: React.SetStateAction<boolean>) => {
    const current = browser.getSnapshot().query
    const prev = Boolean(current.issue_type && current.issue_type !== 'ok')
    const next = typeof value === 'function' ? value(prev) : value
    browser.setQuery({ issue_type: next ? 'any' : '' })
  }, [browser])
  const setSortBy = useCallback((sort_by: SymbolSortBy) => browser.setQuery({ sort_by }), [browser])
  const setSortDir = useCallback((sort_dir: SymbolSortDir) => browser.setQuery({ sort_dir }), [browser])
  const toggleSort = useCallback((col: SymbolSortBy) => {
    const current = browser.getSnapshot().query
    if (current.sort_by === col) {
      browser.setQuery({ sort_dir: current.sort_dir === 'asc' ? 'desc' : 'asc' })
    } else {
      browser.setQuery({ sort_by: col, sort_dir: 'asc' })
    }
  }, [browser])
  const loadSymbolsTracked = browser.refresh
  const loadSymbols = useCallback(async (q?: string, library?: string) => {
    const result = await browser.refresh(q, library)
    return result.status === 'published' ? result.data : null
  }, [browser])
  const refreshSymbols = loadSymbols
  const scrollToSymbol = useCallback((id: string, index?: number | null) => {
    setScrollRequest({ id, index, seq: ++scrollSeqRef.current })
  }, [])
  return { browser, editCoordinator, symbolPages, symbolPage, selection, selected, symbols, shown,
    search, targetLib, filter, issueFilter, issueType, sortBy, sortDir,
    symbolsError, symbolsLoading, resultTotal,
    workspaceTotal, clearSymbolSelection, selectSymbol, setSelection, currentSymbolQuery,
    setSearch, setTargetLib, setFilter, setIssueFilter, setIssueType, setSortBy, setSortDir, toggleSort,
    loadSymbolsTracked, loadSymbols,
    refreshSymbols, scrollRequest, scrollToSymbol }
}

export function useAppData(toastMsg: (message: string) => void) {
  const counts = useStatus()
  const list = useSymbolList(toastMsg)
  const library = useLibraries()
  const extensions = usePlugins()
  const matchesData = useMatches()
  const config = useSettings()
  const packages = useComponentLibraries()
  const activeLib = activeWorkspaceId(config.settings.active_component_library, packages.compLibraries)
  const problems = useIssues(activeLib)
  const types = useComponentTypes()
  const workbench = useWorkbenchLayout(config.settings, config.configReady)
  const center = useCenterNavigation()
  const sidebarActivities = usePluginEntries('sidebar.panel')
  const viewEntries = usePluginEntries('app.view')
  const taskSnapshot = useSyncExternalStore(taskOverview.subscribe, taskOverview.getSnapshot, taskOverview.getSnapshot)
  const librariesError = library.librariesError ? asApiError(library.librariesError) : null
  return { counts, list, library, extensions, problems, matchesData, config, packages, types,
    workbench, center, sidebarActivities, viewEntries, taskSnapshot, activeLib, librariesError }
}

export type AppData = ReturnType<typeof useAppData>
