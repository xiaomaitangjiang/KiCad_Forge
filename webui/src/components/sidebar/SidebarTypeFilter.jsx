import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import { typeColorOf, typeIconOf, typeLabelOf } from '../../lib/typeMetadata'
import { formatNumber } from '../../lib/format'
import Icon from '../../ui/Icon'

/// 元件类型筛选：items 是 [id, 展示名, 计数]，metadata 是全应用共用的类型配置。
/// 展开状态归本区块自己（不受工作库切换、类型表刷新影响 —— 组件没有 key，
/// 重新渲染不会重置展开）。
/// 筛选一律按稳定 ID 提交：点击只发选择意图，选中由 App 的 handler 清。
export default function SidebarTypeFilter({ items, metadata, selectedId, onSelect }) {
  const { t, i18n } = useTranslation()
  const [expanded, setExpanded] = useState(false)
  const [query, setQuery] = useState('')
  const searchable = items.length > 12
  const filter = searchable ? query.trim().toLowerCase() : ''
  const visible = items.filter(([id, name]) => !filter ||
    typeLabelOf(metadata, id, name).toLowerCase().includes(filter) || id.toLowerCase().includes(filter))

  return (
    <div className="section sidebar-types">
      <button type="button" className="section-title section-toggle"
        aria-expanded={expanded}
        onClick={() => setExpanded(v => !v)}>
        <Icon name={expanded ? 'chevronDown' : 'chevronRight'} size={12} />
        <span>{t('sidebar.componentTypes')}</span>
        <span className="section-count">{formatNumber(items.length, i18n.language)}</span>
      </button>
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
      {expanded && <div className="sidebar-type-list">
        {!visible.length && filter && <p className="sidebar-empty">{t('types.noSearchResults')}</p>}
        {visible.map(([id, name, n]) => {
        const color = typeColorOf(metadata, id)
        return (
          <button key={id} type="button"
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
