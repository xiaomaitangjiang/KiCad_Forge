import { useMemo } from 'react'
import { useTranslation } from 'react-i18next'
import { PluginSlot } from './PluginSlot.tsx'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import { isUnclassifiedTypeId, typeDisplayLabel, UNCLASSIFIED_TYPE_ID } from '../lib/typeMetadata.ts'
import type { TypeMap } from '../lib/typeMetadata.ts'
import type { SymbolSortBy, SymbolSortDir } from '../models/symbol-response.ts'
import Icon from '../ui/Icon.tsx'

const ISSUE_OPTIONS = [
  { value: '', labelKey: 'toolbar.allStatuses' },
  { value: 'ok', labelKey: 'toolbar.statusOk' },
  { value: 'any', labelKey: 'toolbar.statusAllIssues' },
  { value: 'footprint_any', labelKey: 'toolbar.statusFootprintIssues' },
  { value: 'model_any', labelKey: 'toolbar.statusModelIssues' },
  { value: 'footprint_unassigned', labelKey: 'issueType.footprint_unassigned' },
  { value: 'footprint_not_found', labelKey: 'issueType.footprint_not_found' },
  { value: 'footprint_ambiguous', labelKey: 'issueType.footprint_ambiguous' },
  { value: 'footprint_stale', labelKey: 'issueType.footprint_stale' },
  { value: 'footprint_check_failed', labelKey: 'issueType.footprint_check_failed' },
  { value: 'model_unassigned', labelKey: 'issueType.model_unassigned' },
  { value: 'model_stale', labelKey: 'issueType.model_stale' },
  { value: 'model_check_failed', labelKey: 'issueType.model_check_failed' },
] as const

const SORT_OPTIONS: { value: SymbolSortBy; labelKey: string }[] = [
  { value: 'name', labelKey: 'toolbar.sortBy.name' },
  { value: 'pins', labelKey: 'toolbar.sortBy.pins' },
  { value: 'type', labelKey: 'toolbar.sortBy.type' },
  { value: 'footprint', labelKey: 'toolbar.sortBy.footprint' },
  { value: 'mpn', labelKey: 'toolbar.sortBy.mpn' },
  { value: 'status', labelKey: 'toolbar.sortBy.status' },
]

/**
 * 首页工具栏：搜索首位、类型/状态/排序筛选控件、当前筛选 chip、右侧插件贡献入口。
 * 窄容器时次要动作自动折行或精简，每个控件都具备清晰的无障碍名称与 title（FW-028）。
 */
interface Props {
  workspaceId?: string
  status: unknown
  search: string
  setSearch(value: string): void
  loadSymbols(value: string): void
  onSearch?(value: string): void
  typeId?: string
  typeList?: [string, string, number][]
  typeMap?: TypeMap
  onSelectType?(id: string): void
  issueType?: string
  onSelectIssueType?(value: string): void
  sortBy?: SymbolSortBy
  sortDir?: SymbolSortDir
  onSortByChange?(col: SymbolSortBy): void
  onSortDirChange?(dir: SymbolSortDir): void
  activeFilters?: { kind: string; kindLabel?: string; label: string; onClear(): void }[]
  onClearAllFilters?(): void
}

export default function Toolbar({
  workspaceId, status,
  search, setSearch, loadSymbols, onSearch,
  typeId = '', typeList = [], typeMap, onSelectType,
  issueType = '', onSelectIssueType,
  sortBy = 'name', sortDir = 'asc', onSortByChange, onSortDirChange,
  activeFilters = [], onClearAllFilters,
}: Props) {
  const { t } = useTranslation()
  const pluginActions = usePluginEntries('toolbar.action')
  const searchLabel = t('toolbar.searchPlaceholder')

  const typeOptions = useMemo(() => {
    const items: { id: string; label: string }[] = []
    const seen = new Set<string>()
    const unknownLabel = t('app.typeUnknown')
    for (const [id, fallback] of typeList) {
      const normalizedId = isUnclassifiedTypeId(id) ? UNCLASSIFIED_TYPE_ID : id
      if (seen.has(normalizedId)) continue
      seen.add(normalizedId)
      items.push({ id: normalizedId, label: typeDisplayLabel(typeMap, normalizedId, unknownLabel, fallback) })
    }
    if (typeId && !seen.has(typeId)) {
      items.unshift({ id: typeId, label: typeDisplayLabel(typeMap, typeId, unknownLabel, typeId) })
    }
    return items
  }, [typeList, typeMap, typeId, t])

  return (
    <div className="toolbar" role="toolbar" aria-label={t('toolbar.label')}>
      <div className="toolbar-search-wrap">
        <Icon name="search" size={14} className="toolbar-search-icon" />
        <input type="search" className="toolbar-search" aria-label={searchLabel} placeholder={searchLabel}
          autoComplete="off" spellCheck="false" value={search}
          onChange={e => {
            setSearch(e.target.value)
            // Search stays within the current library context (unified query state)
            if (onSearch) onSearch(e.target.value)
            else loadSymbols(e.target.value)
          }} />
      </div>

      {(onSelectType || onSelectIssueType || onSortByChange) && (
        <div className="toolbar-controls" data-testid="toolbar-controls">
          {onSelectType && (
            <select
              className="kf-select toolbar-select"
              data-testid="toolbar-type-filter"
              aria-label={t('toolbar.filterType')}
              title={t('toolbar.filterType')}
              value={typeId}
              onChange={(e) => onSelectType(e.target.value)}
            >
              <option value="">{t('toolbar.allTypes')}</option>
              {typeOptions.map(opt => (
                <option key={opt.id} value={opt.id}>{opt.label}</option>
              ))}
            </select>
          )}
          {onSelectIssueType && (
            <select
              className="kf-select toolbar-select"
              data-testid="toolbar-issue-filter"
              aria-label={t('toolbar.filterStatus')}
              title={t('toolbar.filterStatus')}
              value={issueType}
              onChange={(e) => onSelectIssueType(e.target.value)}
            >
              {ISSUE_OPTIONS.map(opt => (
                <option key={opt.value || 'all'} value={opt.value}>{t(opt.labelKey)}</option>
              ))}
            </select>
          )}
          {onSortByChange && (
            <div className="toolbar-sort-group">
              <select
                className="kf-select toolbar-select toolbar-sort-select"
                data-testid="toolbar-sort-by"
                aria-label={t('toolbar.sortLabel')}
                title={t('toolbar.sortLabel')}
                value={sortBy}
                onChange={(e) => onSortByChange(e.target.value as SymbolSortBy)}
              >
                {SORT_OPTIONS.map(opt => (
                  <option key={opt.value} value={opt.value}>{t(opt.labelKey)}</option>
                ))}
              </select>
              {onSortDirChange && (
                <button
                  type="button"
                  className="toolbar-sort-dir"
                  data-testid="toolbar-sort-dir"
                  aria-label={sortDir === 'desc' ? t('toolbar.sortDesc') : t('toolbar.sortAsc')}
                  title={sortDir === 'desc' ? t('toolbar.sortDesc') : t('toolbar.sortAsc')}
                  onClick={() => onSortDirChange(sortDir === 'asc' ? 'desc' : 'asc')}
                >
                  <Icon name={sortDir === 'desc' ? 'sortDesc' : 'sortAsc'} size={13} />
                </button>
              )}
            </div>
          )}
        </div>
      )}

      {activeFilters.length > 0 && (
        <div className="toolbar-filters" data-testid="toolbar-filters">
          {activeFilters.map((chip) => (
            <span key={chip.kind} className="filter-chip" data-filter-kind={chip.kind}>
              {chip.kindLabel ? <span className="filter-chip-kind">{chip.kindLabel}</span> : null}
              <span className="filter-chip-value" title={chip.label}>{chip.label}</span>
              <button
                type="button"
                className="filter-chip-clear"
                aria-label={t('toolbar.clearFilter', { label: chip.label })}
                title={t('toolbar.clearFilter', { label: chip.label })}
                onClick={chip.onClear}
              >
                <Icon name="close" size={11} />
              </button>
            </span>
          ))}
          {activeFilters.length > 1 && onClearAllFilters && (
            <button type="button" className="filter-chip-clear-all" onClick={onClearAllFilters}>
              {t('toolbar.clearAllFilters')}
            </button>
          )}
        </div>
      )}

      <div className="toolbar-actions">
        {pluginActions.length > 0 && <span className="sep" aria-hidden="true" />}
        <PluginSlot slot="toolbar.action" ownerProps={{ workspaceId: workspaceId || null, status }} />
      </div>
    </div>
  )
}
