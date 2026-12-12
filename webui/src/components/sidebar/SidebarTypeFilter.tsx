import { useCallback, useLayoutEffect, useMemo, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { isUnclassifiedTypeId, typeColorOf, typeDisplayLabel, typeIconOf, UNCLASSIFIED_TYPE_ID } from '../../lib/typeMetadata.ts'
import { formatNumber } from '../../lib/format.ts'
import Icon from '../../ui/Icon.tsx'

/// 元件类型筛选：items 是 [id, 展示名, 计数]，metadata 是全应用共用的类型配置。
/// 展开状态归本区块自己（不受工作库切换、类型表刷新影响 —— 组件没有 key，
/// 重新渲染不会重置展开）。
/// 筛选一律按稳定 ID 提交：点击只发选择意图，选中由 App 的 handler 清。
interface Props {
  items: [string, string, number][]
  scopeKey: string
  metadata: import('../../lib/typeMetadata.ts').TypeMap
  selectedId?: string
  unclassifiedCount: number
  onSelect(id: string): void
  onSelectUnclassified?(): void
  onClassify(): void
  onOpenTypes(): void
}

export default function SidebarTypeFilter({ items, scopeKey, metadata, selectedId, unclassifiedCount, onSelect, onSelectUnclassified, onClassify, onOpenTypes }: Props) {
  const { t, i18n } = useTranslation()
  const [expanded, setExpanded] = useState(false)
  const [query, setQuery] = useState('')
  const [hintDismissed, setHintDismissed] = useState(false)
  const unknownLabel = t('app.typeUnknown')
  const unclassifiedLabel = typeDisplayLabel(metadata, UNCLASSIFIED_TYPE_ID, unknownLabel)
  const searchable = items.length > 12
  const filter = searchable ? query.trim().toLowerCase() : ''
  const visible = useMemo(() => items.filter(([id, name]) => !filter ||
    typeDisplayLabel(metadata, id, unknownLabel, name).toLowerCase().includes(filter) ||
    id.toLowerCase().includes(filter)),
  [items, metadata, unknownLabel, filter])
  const listRef = useRef<HTMLDivElement>(null)
  const scroll = useRef<{ scopeKey: string; filter: string; top: number; id?: string; offset: number } | null>(null)

  const rememberPosition = useCallback((list: HTMLElement) => {
    const top = list.scrollTop
    const anchor = [...list.querySelectorAll<HTMLElement>(':scope > [data-type-id]')].find(row => row.dataset.typeId != null && row.offsetTop + row.offsetHeight > top)
    scroll.current = { scopeKey, filter, top, id: anchor?.dataset.typeId, offset: top - (anchor?.offsetTop ?? 0) }
  }, [scopeKey, filter])

  useLayoutEffect(() => {
    const list = listRef.current
    if (!list) return
    const saved = scroll.current
    if (saved && saved.scopeKey === scopeKey && saved.filter === filter) {
      const anchor = [...list.querySelectorAll<HTMLElement>(':scope > [data-type-id]')].find(row => row.dataset.typeId === saved.id)
      list.scrollTop = anchor?.dataset.typeId != null ? anchor.offsetTop + saved.offset : saved.top
    } else {
      list.scrollTop = 0
    }
    rememberPosition(list)
  }, [expanded, filter, rememberPosition, scopeKey, visible])

  const handleUnclassifiedClick = () => {
    if (onSelectUnclassified) onSelectUnclassified()
    else onSelect(UNCLASSIFIED_TYPE_ID)
  }

  return (
    <div className="section sidebar-types">
      <div className="sidebar-types-heading">
        <div className="sidebar-types-title-group">
          <button type="button" className="section-title section-toggle" title={t('sidebar.typeCountScope')}
            aria-expanded={expanded}
            onClick={() => setExpanded(v => !v)}>
            <Icon name={expanded ? 'chevronDown' : 'chevronRight'} size={12} />
            <span>{t('sidebar.componentTypes')}</span>
            {unclassifiedCount === 0 && (
              <span className="section-count">{formatNumber(items.length, i18n.language)}</span>
            )}
          </button>
          {unclassifiedCount > 0 && (
            <button type="button"
              className={`sidebar-unclassified-pill${selectedId === UNCLASSIFIED_TYPE_ID ? ' active' : ''}`}
              data-testid="unclassified-count"
              aria-pressed={selectedId === UNCLASSIFIED_TYPE_ID}
              aria-label={t('sidebar.viewUnclassified', { count: formatNumber(unclassifiedCount, i18n.language) })}
              title={t('sidebar.viewUnclassified', { count: formatNumber(unclassifiedCount, i18n.language) })}
              onClick={handleUnclassifiedClick}>
              <span>{unclassifiedLabel}</span>{' '}
              <span className="sidebar-unclassified-num">{formatNumber(unclassifiedCount, i18n.language)}</span>
            </button>
          )}
        </div>
        <div className="sidebar-types-actions">
          <button type="button" className={`sidebar-heading-btn sidebar-classify${unclassifiedCount > 0 ? ' attention' : ''}`}
            data-testid="sidebar-auto-classify" aria-label={t('toolbar.autoClassify')} title={t('toolbar.autoClassify')}
            onClick={onClassify}>
            <Icon name="sparkles" size={14} />
          </button>
          <button type="button" className="sidebar-heading-btn" data-testid="sidebar-open-types"
            aria-label={t('sidebar.manageTypes')} title={t('sidebar.manageTypes')} onClick={onOpenTypes}>
            <Icon name="gear" size={14} />
          </button>
        </div>
      </div>
      {expanded && unclassifiedCount > 0 && !hintDismissed && (
        <div className="sidebar-types-hint" data-testid="unclassified-hint">
          <span>{t('sidebar.unclassified', { count: formatNumber(unclassifiedCount, i18n.language) })}</span>
          <button type="button" className="sidebar-classify-now" data-testid="classify-now" onClick={onClassify}>
            {t('sidebar.classifyNow')}
          </button>
          <button type="button" className="sidebar-hint-close" data-testid="dismiss-unclassified-hint"
            aria-label={t('sidebar.dismissHint')} title={t('sidebar.dismissHint')}
            onClick={() => setHintDismissed(true)}><Icon name="close" size={11} /></button>
        </div>
      )}
      {/* 图标/名称/颜色一律取自同一份类型配置；认不出的历史 ID 原样显示 */}
      {expanded && searchable && <div className="sidebar-library-filter">
        <Icon name="search" size={12} className="sidebar-filter-icon" />
        <input type="search" className="sidebar-filter-input" value={query}
          placeholder={t('types.search')} aria-label={t('types.search')}
          onChange={event => setQuery(event.target.value)}
          onKeyDown={event => {
            if (event.key === 'Escape' && query) {
              event.stopPropagation()
              setQuery('')
            }
          }} />
      </div>}
      {expanded && <div className="sidebar-type-list" ref={listRef}
        onScroll={event => rememberPosition(event.currentTarget)}>
        {!visible.length && filter && <p className="sidebar-empty">{t('types.noSearchResults')}</p>}
        {visible.map(([id, name, n]) => {
        const color = typeColorOf(metadata, id)
        const unclassified = isUnclassifiedTypeId(id)
        const selected = unclassified ? selectedId === UNCLASSIFIED_TYPE_ID : selectedId === id
        return (
          <button key={id} type="button" data-type-id={id}
            className={`nav-item${selected ? ' active' : ''}`}
            aria-pressed={selected}
            onClick={() => (unclassified ? handleUnclassifiedClick() : onSelect(id))}>
            <span className="type-dot" aria-hidden="true"
              style={color ? { color } : undefined}>{typeIconOf(metadata, id)}</span>
            <span className="nav-item-label">{typeDisplayLabel(metadata, id, unknownLabel, name)}</span>
            <span className="badge">{formatNumber(n, i18n.language)}</span>
          </button>
        )
        })}
      </div>}
    </div>
  )
}
