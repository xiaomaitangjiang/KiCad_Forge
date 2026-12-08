import { useTranslation } from 'react-i18next'
import { PluginSlot } from './PluginSlot.tsx'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import Icon from '../ui/Icon.tsx'

/**
 * 首页工具栏：搜索首位、当前筛选 chip、右侧宿主批量操作与插件贡献入口。
 * 窄容器时次要动作只留图标（CSS container query），所以每个图标按钮都必须
 * 有无障碍名称与 title，不能只靠可见文字（ED 界面验收：可访问名称不裁剪）。
 */
interface Props {
  classify(): void
  classifyScopeLabel?: string
  checkCorrespondence(): void
  autoMatch(): void
  showDuplicates?(): void
  workspaceId?: string
  status: unknown
  search: string
  setSearch(value: string): void
  loadSymbols(value: string): void
  onSearch?(value: string): void
  activeFilters?: { kind: string; kindLabel?: string; label: string; onClear(): void }[]
  onClearAllFilters?(): void
}

export default function Toolbar({
  classify, classifyScopeLabel, checkCorrespondence, autoMatch, showDuplicates, workspaceId, status,
  search, setSearch, loadSymbols, onSearch,
  activeFilters = [], onClearAllFilters,
}: Props) {
  const { t } = useTranslation()
  const pluginActions = usePluginEntries('toolbar.action')
  const autoClassifyLabel = t('toolbar.autoClassify')
  const checkLabel = t('toolbar.check')
  const autoMatchLabel = t('toolbar.autoMatch')
  const searchLabel = t('toolbar.searchPlaceholder')
  const duplicatesLabel = t('duplicates.title')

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
        <button type="button" className="btn-ghost toolbar-action-btn" onClick={classify}
          aria-label={autoClassifyLabel}
          title={classifyScopeLabel ? t('classifying.toolbarScope', { scope: classifyScopeLabel }) : autoClassifyLabel}>
          <Icon name="upload" size={14} />
          <span className="toolbar-action-label">{autoClassifyLabel}</span>
        </button>
        {classifyScopeLabel && <span className="toolbar-classify-scope" title={classifyScopeLabel}>{classifyScopeLabel}</span>}
        <button type="button" className="btn-ghost toolbar-action-btn" onClick={checkCorrespondence}
          aria-label={checkLabel} title={checkLabel}>
          <Icon name="doc" size={14} />
          <span className="toolbar-action-label">{checkLabel}</span>
        </button>
        <button type="button" className="btn-ghost toolbar-action-btn" onClick={autoMatch}
          aria-label={autoMatchLabel} title={autoMatchLabel}>
          <Icon name="link" size={14} />
          <span className="toolbar-action-label">{autoMatchLabel}</span>
        </button>
        {showDuplicates && <button type="button" className="btn-ghost toolbar-action-btn"
          aria-label={duplicatesLabel} title={duplicatesLabel} onClick={showDuplicates}>
          <Icon name="search" size={14} />
          <span className="toolbar-action-label">{duplicatesLabel}</span>
        </button>}
        {pluginActions.length > 0 && <span className="sep" aria-hidden="true" />}
        <PluginSlot slot="toolbar.action" ownerProps={{ workspaceId: workspaceId || null, status }} />
      </div>
    </div>
  )
}
