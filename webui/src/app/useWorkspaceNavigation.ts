import { useCallback, useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { symbolQuery, symbolTypeScope } from '../models/symbol-pages.ts'
import type { LibraryScope } from '../models/api-requests.ts'
import { isUnclassifiedTypeId, mergeUnclassifiedTypeCounts, typeDisplayLabel, UNCLASSIFIED_TYPE_ID } from '../lib/typeMetadata.ts'
import type { DuplicateMember } from '../models/workspace.ts'
import type { BottomProblem } from '../workbench/BottomPanel.tsx'
import { CENTER_SETTINGS } from '../workbench/useCenterNavigation.ts'
import type { AppData } from './useAppData.ts'

const VALID_SYMBOL_ISSUE_FILTERS = new Set([
  'any', 'ok', 'footprint_any', 'model_any',
  'footprint_unassigned', 'footprint_not_found', 'footprint_ambiguous', 'footprint_stale', 'footprint_check_failed',
  'model_unassigned', 'model_stale', 'model_check_failed',
])

export function activeWorkspaceId(configured: string | undefined, libraries: readonly {id: string}[]) {
  if (configured === '') return ''
  return libraries.find(lib => lib.id === configured)?.id ?? libraries[0]?.id ?? ''
}

export function useWorkspaceNavigation(data: AppData, toastMsg: (message: string) => void) {
  const { t } = useTranslation()
  const { libraries, loadLibraries } = data.library
  const { issues, loadIssues } = data.problems
  const { setSettings, loadSettings } = data.config
  const { typeMap, error: compTypesError } = data.types
  const { browser, symbolPages, symbolPage, targetLib, filter, issueType, symbolsError,
    clearSymbolSelection, setSelection, currentSymbolQuery, setSearch, setTargetLib, setFilter,
    setIssueFilter, setIssueType, loadSymbols, scrollToSymbol } = data.list
  const { center, workbench, activeLib, viewEntries, taskSnapshot, librariesError } = data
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
  async function locateSymbol(
    target: { symbolId: string; libraryId?: string; componentLibraryId?: string },
    signal?: AbortSignal,
  ) {
    const before = JSON.stringify(currentSymbolQuery())
    const query = symbolQuery({
      library: target.libraryId || '',
      component_library_id: target.componentLibraryId ?? '',
    })
    const { page, commit } = await symbolPages.readLocation(query, target.symbolId, signal)
    if (signal?.aborted) return
    if (before !== JSON.stringify(currentSymbolQuery()) || !page.items.some(row => row.id === target.symbolId)
        || !commit()) throw new Error(t('duplicates.locateFailed'))
    center.ensureHomeOpen()
    browser.setQuery(query)
    if (target.componentLibraryId !== undefined) {
      setSettings(previous => ({ ...previous, active_component_library: target.componentLibraryId || '' }))
    }
    setSelection({ ids: [target.symbolId], activeId: target.symbolId, anchorId: target.symbolId })
    scrollToSymbol(target.symbolId, page.located_index)
  }

  async function locateDuplicate(member: DuplicateMember, signal: AbortSignal) {
    await locateSymbol({
      symbolId: member.id,
      libraryId: member.library_id,
      componentLibraryId: member.component_library_id || '',
    }, signal)
  }

  const [showAutoMatch, setShowAutoMatch] = useState(false)

  function toggleIssues() {
    setIssueFilter(prev => !prev)
    setFilter('')
    clearSymbolSelection()
  }

  async function checkCorrespondence() {
    // 用本次请求的返回值，不要读刷新前的 issues 状态
    const list = await loadIssues(activeLib ? { component_library_id: activeLib } : {})
    if (!list) { toastMsg(t('toast.loadFailed')); return }
    if (list.length > 0) {
      workbench.openBottomPanel('problems')
    } else {
      toastMsg(t('toast.noIssues'))
    }
  }

  async function selectProblem(problem: BottomProblem) {
    if (!problem.symbolId) return
    try {
      await locateSymbol({
        symbolId: problem.symbolId,
        libraryId: problem.libraryId || '',
        componentLibraryId: problem.componentLibraryId ?? activeLib,
      })
    } catch {
      toastMsg(t('workbench.problemLocateFailed'))
    }
  }

  function filterProblemsInList(issueCode?: string) {
    center.ensureHomeOpen()
    const target = issueCode && VALID_SYMBOL_ISSUE_FILTERS.has(issueCode) ? issueCode : 'any'
    setIssueType(target)
    setFilter('')
    clearSymbolSelection()
  }
  function selectAllSymbols() {
    center.ensureHomeOpen()
    void browser.showAll()
  }
  function selectIssues() { center.ensureHomeOpen(); toggleIssues(); clearSymbolSelection() }
  function runAutoMatch() { setShowAutoMatch(true); clearSymbolSelection() }
  function selectType(id: string) { center.ensureHomeOpen(); setFilter(id); clearSymbolSelection() }
  function selectUnclassified() {
    center.ensureHomeOpen()
    browser.setQuery({ type_id: UNCLASSIFIED_TYPE_ID, issue_type: '', issue_only: false })
    clearSymbolSelection()
  }
  function viewUnclassifiedInScope(scopeParams: LibraryScope) {
    const nextLibId = scopeParams.library_id || ''
    const ownerPkgId = nextLibId
      ? (libraries.find(lib => lib.id === nextLibId)?.component_library_id ?? scopeParams.component_library_id ?? '')
      : (scopeParams.component_library_id || '')
    center.ensureHomeOpen()
    const workspaceChanged = ownerPkgId !== activeLib
    setSettings(prev => ({ ...prev, active_component_library: ownerPkgId }))
    if (workspaceChanged) {
      void api.saveConfig({ active_component_library: ownerPkgId }).catch(() => {})
    }
    browser.setQuery({
      q: '',
      component_library_id: ownerPkgId,
      library: nextLibId,
      type_id: UNCLASSIFIED_TYPE_ID,
      issue_type: '',
      issue_only: false,
    })
    clearSymbolSelection()
  }
  function selectIssueType(code: string) { center.ensureHomeOpen(); setIssueType(code); clearSymbolSelection() }
  const clearTypeFilter = useCallback(() => { setFilter(''); clearSymbolSelection() }, [setFilter, clearSymbolSelection])
  const clearIssueFilter = useCallback(() => { setIssueType(''); clearSymbolSelection() }, [setIssueType, clearSymbolSelection])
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
  const typeList = useMemo(() => mergeUnclassifiedTypeCounts(
    symbolPage.sidebarTypeScope === sidebarTypeScope ? symbolPage.sidebarTypeCounts : null,
  ), [sidebarTypeScope, symbolPage.sidebarTypeScope, symbolPage.sidebarTypeCounts])

  const unclassifiedCount = useMemo(() => typeList.reduce((total, [id, , count]) =>
    total + (isUnclassifiedTypeId(id) ? count : 0), 0), [typeList])

  // 列表用 UUID 区分同名符号；来源名从当前库快照取，不把展示名写进对象。
  const libraryNames = useMemo(() => {
    const map: Record<string, string> = {}
    libraries.forEach(l => { map[l.id] = l.name })
    return map
  }, [libraries])

  const { bottomProblems, totalProblemsCount } = useMemo(() => {
    const list: BottomProblem[] = []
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
        id: issue.id,
        source: issue.symbol || 'check',
        severity: (issue.severity || 'warning').toLowerCase(),
        message: issue.issue || String(issue.message || ''),
        symbolId: issue.symbol_id || '',
        libraryId: issue.library_id || '',
        libraryName: issue.library_name || '',
        componentLibraryId: issue.component_library_id || '',
        issueType: issue.issue_type || '',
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
      const label = typeDisplayLabel(typeMap, filter, t('app.typeUnknown'), fallbackName)
      chips.push({ kind: 'type', kindLabel: t('toolbar.filterType'), label, onClear: clearTypeFilter })
    }
    if (issueType) {
      const issueLabelMap: Record<string, string> = {
        ok: t('toolbar.statusOk'),
        any: t('toolbar.statusAllIssues'),
        footprint_any: t('toolbar.statusFootprintIssues'),
        model_any: t('toolbar.statusModelIssues'),
        footprint_unassigned: t('issueType.footprint_unassigned'),
        footprint_not_found: t('issueType.footprint_not_found'),
        footprint_ambiguous: t('issueType.footprint_ambiguous'),
        footprint_stale: t('issueType.footprint_stale'),
        footprint_check_failed: t('issueType.footprint_check_failed'),
        model_unassigned: t('issueType.model_unassigned'),
        model_stale: t('issueType.model_stale'),
        model_check_failed: t('issueType.model_check_failed'),
      }
      const isOk = issueType === 'ok'
      chips.push({
        kind: 'issues',
        kindLabel: isOk ? t('toolbar.filterStatus') : t('sidebar.issues'),
        label: issueLabelMap[issueType] || issueType,
        onClear: clearIssueFilter,
      })
    }
    if (targetLib) {
      chips.push({ kind: 'library', kindLabel: t('toolbar.filterLibrary'), label: libraryNames[targetLib] || targetLib, onClear: clearLibraryFilter })
    }
    return chips
  }, [filter, issueType, targetLib, typeList, typeMap, libraryNames, t, clearTypeFilter, clearIssueFilter, clearLibraryFilter])
  return { openPluginView, pasteTargets, switchWorkspace, selectLibrary, showDuplicateScan,
    setShowDuplicateScan, locateSymbol, locateDuplicate, showAutoMatch, setShowAutoMatch, checkCorrespondence,
    selectProblem, filterProblemsInList,
    selectAllSymbols, selectIssues, runAutoMatch, selectType, selectUnclassified, viewUnclassifiedInScope,
    selectIssueType, clearSearch,
    openSettings, sidebarTypeScope, typeList, unclassifiedCount, libraryNames, bottomProblems, totalProblemsCount,
    activeFilters }
}
