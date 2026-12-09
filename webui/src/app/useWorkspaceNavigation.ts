import { useCallback, useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { symbolQuery, symbolTypeScope } from '../models/symbol-pages.ts'
import { typeLabelOf } from '../lib/typeMetadata.ts'
import type { DuplicateMember, SuggestedMatch } from '../models/workspace.ts'
import { CENTER_SETTINGS } from '../workbench/useCenterNavigation.ts'
import type { AppData } from './useAppData.ts'

export function activeWorkspaceId(configured: string | undefined, libraries: readonly {id: string}[]) {
  if (configured === '') return ''
  return libraries.find(lib => lib.id === configured)?.id ?? libraries[0]?.id ?? ''
}

export function useWorkspaceNavigation(data: AppData, toastMsg: (message: string) => void) {
  const { t } = useTranslation()
  const { libraries, loadLibraries } = data.library
  const { issues, loadIssues } = data.problems
  const { loadMatches } = data.matchesData
  const { setSettings, loadSettings } = data.config
  const { typeMap, error: compTypesError } = data.types
  const { browser, symbolPages, symbolPage, targetLib, filter, issueFilter, symbolsError,
    clearSymbolSelection, setSelection, currentSymbolQuery, setSearch, setTargetLib, setFilter,
    setIssueFilter, loadSymbols, scrollToSymbol } = data.list
  const { center, activeLib, viewEntries, taskSnapshot, librariesError } = data
  const openPluginView = useCallback((localId: string) => {
    const entry = viewEntries.find((item) => item.contribution?.localId === localId)
    if (entry) center.selectView(entry.options.id)
  }, [viewEntries, center])

  const pasteTargets = useMemo(() => {
    if (!activeLib) return libraries
    return libraries.filter(lib => lib.component_library_id === activeLib)
  }, [libraries, activeLib])

  async function switchWorkspace(id: string) {
    center.ensureHomeOpen()
    setSettings(prev => ({ ...prev, active_component_library: id }))
    loadLibraries()
    await browser.switchWorkspace(id, () => api.saveConfig({ active_component_library: id }))
  }

  async function selectLibrary(libId: string) {
    center.ensureHomeOpen()
    setFilter(''); clearSymbolSelection(); setTargetLib(libId)
    loadSymbols(browser.getSnapshot().query.q, libId)
  }

  const [showDuplicateScan, setShowDuplicateScan] = useState(false)
  async function locateDuplicate(member: DuplicateMember, signal: AbortSignal) {
    const before = JSON.stringify(currentSymbolQuery())
    const query = symbolQuery({ library: member.library_id,
      component_library_id: member.component_library_id })
    const { page, commit } = await symbolPages.readLocation(query, member.id, signal)
    if (signal.aborted) return
    if (before !== JSON.stringify(currentSymbolQuery()) || !page.items.some(row => row.id === member.id)
        || !commit()) throw new Error(t('duplicates.locateFailed'))
    center.ensureHomeOpen()
    browser.setQuery(query)
    setSettings(previous => ({ ...previous, active_component_library: member.component_library_id || '' }))
    setSelection({ ids: [member.id], activeId: member.id, anchorId: member.id })
    scrollToSymbol(member.id, page.located_index)
  }

  const [matchList, setMatchList] = useState<SuggestedMatch[] | null>(null)

  function toggleIssues() {
    setIssueFilter(prev => !prev)
    setFilter('')
    clearSymbolSelection()
  }

  async function checkCorrespondence() {
    // 用本次请求的返回值，不要读刷新前的 issues 状态
    const list = await loadIssues()
    if (!list) { toastMsg(t('toast.loadFailed')); return }
    toastMsg(list.length === 0 ? t('toast.noIssues') : t('toast.issuesFound', { count: list.length }))
  }
  async function autoMatch() {
    // useRequest.load returns the fresh data — the `matches` state is stale here
    const list = await loadMatches() || []
    setMatchList(list)
  }

  function selectAllSymbols() {
    center.ensureHomeOpen()
    void browser.showAll()
  }
  function selectIssues() { center.ensureHomeOpen(); toggleIssues(); clearSymbolSelection() }
  function runAutoMatch() { autoMatch(); clearSymbolSelection() }
  function selectType(id: string) { center.ensureHomeOpen(); setFilter(id); clearSymbolSelection() }
  const clearTypeFilter = useCallback(() => { setFilter(''); clearSymbolSelection() }, [setFilter, clearSymbolSelection])
  const clearIssueFilter = useCallback(() => { setIssueFilter(false); clearSymbolSelection() }, [setIssueFilter, clearSymbolSelection])
  const clearLibraryFilter = useCallback(() => {
    setTargetLib('')
    clearSymbolSelection()
    loadSymbols(browser.getSnapshot().query.q, '')
  }, [browser, setTargetLib, clearSymbolSelection, loadSymbols])
  const clearSearch = useCallback(() => {
    setSearch('')
    loadSymbols('', browser.getSnapshot().query.library)
  }, [browser, setSearch, loadSymbols])
  function openSettings() { loadSettings(); center.select(CENTER_SETTINGS) }

  const sidebarTypeScope = symbolTypeScope(currentSymbolQuery())
  const typeList = useMemo(() => (
    symbolPage.sidebarTypeScope === sidebarTypeScope ? symbolPage.sidebarTypeCounts || [] : []
  ).map<[string, string, number]>(({ type_id, count }) => [type_id, type_id, count]),
  [sidebarTypeScope, symbolPage.sidebarTypeScope, symbolPage.sidebarTypeCounts])

  const unclassifiedCount = useMemo(() => typeList.reduce((total, [id, , count]) =>
    total + (!id || id === 'Unknown' ? count : 0), 0), [typeList])

  // 列表用 UUID 区分同名符号；来源名从当前库快照取，不把展示名写进对象。
  const libraryNames = useMemo(() => {
    const map: Record<string, string> = {}
    libraries.forEach(l => { map[l.id] = l.name })
    return map
  }, [libraries])

  const { bottomProblems, totalProblemsCount } = useMemo(() => {
    const list = []
    let nonIssueCount = 0
    const add = (source: string, error: unknown) => {
      if (error) {
        nonIssueCount += 1
        list.push({ source, severity: 'error', message: asApiError(error).message })
      }
    }
    add('symbols', symbolsError)
    add('libraries', librariesError)
    add('types', compTypesError)
    for (const issue of issues.slice(0, 200)) {
      list.push({
        source: issue.symbol || 'check',
        severity: issue.severity || 'warning',
        message: issue.issue || String(issue.message || ''),
      })
    }
    for (const task of taskSnapshot.tasks) {
      if (task.state === 'failed' && task.error) {
        nonIssueCount += 1
        list.push({ source: task.pluginId || task.action, severity: 'error', message: task.error })
      }
    }
    return { bottomProblems: list, totalProblemsCount: nonIssueCount + issues.length }
  }, [symbolsError, librariesError, compTypesError, issues, taskSnapshot.tasks])

  const activeFilters = useMemo(() => {
    const chips = []
    if (filter) {
      const fallbackName = (typeList.find(([id]) => id === filter) || [])[1] || filter
      const label = typeLabelOf(typeMap, filter, fallbackName) || t('app.typeUnknown')
      chips.push({ kind: 'type', kindLabel: t('toolbar.filterType'), label, onClear: clearTypeFilter })
    }
    if (issueFilter) {
      chips.push({ kind: 'issues', kindLabel: t('toolbar.filterStatus'), label: t('toolbar.filterIssuesOnly'), onClear: clearIssueFilter })
    }
    if (targetLib) {
      chips.push({ kind: 'library', kindLabel: t('toolbar.filterLibrary'), label: libraryNames[targetLib] || targetLib, onClear: clearLibraryFilter })
    }
    return chips
  }, [filter, issueFilter, targetLib, typeList, typeMap, libraryNames, t, clearTypeFilter, clearIssueFilter, clearLibraryFilter])
  return { openPluginView, pasteTargets, switchWorkspace, selectLibrary, showDuplicateScan,
    setShowDuplicateScan, locateDuplicate, matchList, setMatchList, checkCorrespondence,
    autoMatch, selectAllSymbols, selectIssues, runAutoMatch, selectType, clearSearch,
    openSettings, sidebarTypeScope, typeList, unclassifiedCount, libraryNames, bottomProblems, totalProblemsCount,
    activeFilters }
}
