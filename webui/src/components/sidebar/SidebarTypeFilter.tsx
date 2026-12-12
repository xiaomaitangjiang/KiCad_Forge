import { useCallback, useLayoutEffect, useMemo, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { typeColorOf, typeIconOf, typeLabelOf } from '../../lib/typeMetadata.ts'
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
  onClassify(): void
  onOpenTypes(): void
}

export default function SidebarTypeFilter({ items, scopeKey, metadata, selectedId, unclassifiedCount, onSelect, onClassify, onOpenTypes }: Props) {
  const { t, i18n } = useTranslation()
  const [expanded, setExpanded] = useState(false)
  const [query, setQuery] = useState('')
  const [hintDismissed, setHintDismissed] = useState(false)
  const searchable = items.length > 12
  const filter = searchable ? query.trim().toLowerCase() : ''
  const visible = useMemo(() => items.filter(([id, name]) => !filter ||
    typeLabelOf(metadata, id, name).toLowerCase().includes(filter) || id.toLowerCase().includes(filter)),
  [items, metadata, filter])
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

  return (
    <div className="section sidebar-types">
      <div className="sidebar-types-heading">
        <button type="button" className="section-title section-toggle" title={t('sidebar.typeCountScope')}
          aria-expanded={expanded}
          onClick={() => setExpanded(v => !v)}>
          <Icon name={expanded ? 'chevronDown' : 'chevronRight'} size={12} />
          <span>{t('sidebar.componentTypes')}</span>
          <span className="section-count">{formatNumber(items.length, i18n.language)}</span>
        </button>
        <button type="button" className={`icon-btn sidebar-classify${unclassifiedCount > 0 ? ' attention' : ''}`}
          data-testid="sidebar-auto-classify" aria-label={t('toolbar.autoClassify')} title={t('toolbar.autoClassify')}
          onClick={onClassify}>
          <Icon name="sparkles" size={14} />
          {unclassifiedCount > 0 && <span className="sidebar-classify-badge" data-testid="unclassified-count">
            {formatNumber(unclassifiedCount, i18n.language)}
          </span>}
        </button>
        <button type="button" className="icon-btn" data-testid="sidebar-open-types"
          aria-label={t('sidebar.manageTypes')} title={t('sidebar.manageTypes')} onClick={onOpenTypes}>
          <Icon name="gear" size={14} />
        </button>
      </div>
      {expanded && unclassifiedCount > 0 && !hintDismissed && (
        <div className="sidebar-types-hint" data-testid="unclassified-hint">
          <span>{t('sidebar.unclassified', { count: formatNumber(unclassifiedCount, i18n.language) })}</span>
          <button type="button" className="sidebar-classify-now" data-testid="classify-now" onClick={onClassify}>
            {t('sidebar.classifyNow')}
          </button>
          <button type="button" className="icon-btn" data-testid="dismiss-unclassified-hint"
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
        return (
          <button key={id} type="button" data-type-id={id}
            className={`nav-item${selectedId === id ? ' active' : ''}`}
            aria-pressed={selectedId === id}
            onClick={() => onSelect(id)}>
            <span className="type-dot" aria-hidden="true"
              style={color ? { color } : undefined}>{typeIconOf(metadata, id)}</span>
            <span className="nav-item-label">{typeLabelOf(metadata, id, name)}</span>
            <span className="badge">{formatNumber(n, i18n.language)}</span>
          </button>
        )
        })}
      </div>}
    </div>
  )
}
