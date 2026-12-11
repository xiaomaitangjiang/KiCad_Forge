import { asApiError } from '../api.ts'
import { formatStatusCount } from '../lib/format.ts'
import { typeDisplayLabel, type TypeMap } from '../lib/typeMetadata.ts'
import type { Issue } from '../models/workspace.ts'
import type { BottomProblem } from '../workbench/BottomPanel.tsx'
import type { SymbolBrowserStoreState } from '../stores/symbolBrowserStore.ts'

interface ProblemInputs {
  symbolsError: unknown
  librariesError: unknown
  compTypesError: string | null
  issues: Issue[]
  tasks: readonly { state: string; error?: string; pluginId?: string; action: string }[]
}

export function deriveBottomProblems({
  symbolsError,
  librariesError,
  compTypesError,
  issues,
  tasks,
}: ProblemInputs): { bottomProblems: BottomProblem[]; totalProblemsCount: number } {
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
  for (const task of tasks) {
    if (task.state === 'failed' && task.error) {
      nonIssueCount += 1
      list.push({ source: task.pluginId || task.action, severity: 'error', message: task.error })
    }
  }
  return { bottomProblems: list, totalProblemsCount: nonIssueCount + issues.length }
}

export function deriveLibraryStats(
  status: SymbolBrowserStoreState['status'],
  language: string,
  t: (key: string, params?: Record<string, unknown>) => string,
) {
  const known = status.known === true
  const formattedSymbolTotal = formatStatusCount(status, 'symbols', language)
  const libraryStatsText = t('toolbar.symbolsFootprints', {
    symbols: formattedSymbolTotal,
    footprints: formatStatusCount(status, 'footprints', language),
  })
  const libraryStatsNotice = !known
    ? t('app.loadingSymbols')
    : (status.stale
      ? (status.reason === 'error' && status.error
        ? t('status.loadFailed', { error: status.error })
        : t('lcsc.refreshReason.status'))
      : '')
  return { formattedSymbolTotal, libraryStatsText, libraryStatsNotice }
}

interface FilterChipInputs {
  filter: string
  issueType: string
  targetLib: string
  typeList: [string, string, number][]
  typeMap: TypeMap
  libraryNames: Record<string, string>
  t: (key: string) => string
  clearTypeFilter(): void
  clearIssueFilter(): void
  clearLibraryFilter(): void
}

export function deriveActiveFilters({
  filter,
  issueType,
  targetLib,
  typeList,
  typeMap,
  libraryNames,
  t,
  clearTypeFilter,
  clearIssueFilter,
  clearLibraryFilter,
}: FilterChipInputs) {
  const chips: { kind: string; kindLabel: string; label: string; onClear(): void }[] = []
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
    chips.push({
      kind: 'library',
      kindLabel: t('toolbar.filterLibrary'),
      label: libraryNames[targetLib] || targetLib,
      onClear: clearLibraryFilter,
    })
  }
  return chips
}
