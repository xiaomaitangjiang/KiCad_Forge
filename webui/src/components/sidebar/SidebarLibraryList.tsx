import { useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { formatNumber } from '../../lib/format.ts'
import Icon from '../../ui/Icon.tsx'

const FILTER_SHOW_THRESHOLD = 12

/// 符号库列表：工作库范围内的一层平铺列表（workspaceId 为空 = 显示全部库，
/// 向后兼容）。删除只是「请求删除」意图：不在这里改任何状态，也不能连带
/// 触发选中，所以 × 必须自己阻止冒泡。
export interface LibraryItem { id: string; name: string; locked?: boolean; component_library_id?: string }
interface Props {
  items: LibraryItem[]
  selectedId?: string
  workspaceId?: string
  onSelect?(id: string): void
  onDeleteRequest(request: { kind: 'symbol'; lib: LibraryItem }): void
}

export default function SidebarLibraryList({ items, workspaceId, selectedId, onSelect, onDeleteRequest }: Props) {
  const { t, i18n } = useTranslation()
  const [query, setQuery] = useState('')

  // Workspace filter: show only libraries of the active component library
  // (empty workspaceId → show everything, backwards compatible)
  const visibleLibraries = useMemo(() => (
    workspaceId ? items.filter(l => l.component_library_id === workspaceId) : items
  ), [items, workspaceId])

  const showFilter = visibleLibraries.length > FILTER_SHOW_THRESHOLD
  const filteredLibraries = useMemo(() => {
    const q = showFilter ? query.trim().toLowerCase() : ''
    if (!q) return visibleLibraries
    return visibleLibraries.filter(l => String(l.name || '').toLowerCase().includes(q))
  }, [visibleLibraries, showFilter, query])

  return (
    <div className="section sidebar-libraries">
      <div className="section-title">
        <span>{t('sidebar.libraries')}</span>
        {visibleLibraries.length > 0 && (
          <span className="section-count">{formatNumber(visibleLibraries.length, i18n.language)}</span>
        )}
      </div>
      {showFilter && (
        <div className="sidebar-library-filter">
          <Icon name="search" size={12} className="sidebar-filter-icon" />
          <input
            type="search"
            className="sidebar-filter-input"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === 'Escape' && query) {
                e.stopPropagation()
                setQuery('')
              }
            }}
            placeholder={t('sidebar.filterLibraries')}
            aria-label={t('sidebar.filterLibraries')}
            autoComplete="off"
            spellCheck="false"
          />
        </div>
      )}
      <div className="sidebar-library-list" role="listbox" aria-label={t('sidebar.libraries')}>
        {filteredLibraries.map(l => {
          const isActive = selectedId === l.id
          return (
            <div key={l.id}
              className={`nav-item sidebar-library-row${isActive ? ' active' : ''}`}
              data-locked={l.locked ? 'true' : undefined}
              onClick={() => onSelect?.(l.id)}>
              <button type="button"
                role="option"
                aria-selected={isActive}
                className="sidebar-library-name"
                title={l.name}
                onClick={(e) => { e.stopPropagation(); onSelect?.(l.id) }}>
                <span className="dot dot-ok" aria-hidden="true" />
                {l.locked ? (
                  <Icon name="lock" size={12} className="sidebar-lock-icon"
                    title={t('sidebar.protectedLibrary')}
                    aria-label={t('sidebar.protectedLibrary')} />
                ) : null}
                <span className="sidebar-library-label">{l.name}</span>
              </button>
              {/* Delete — symbol library: unregister by default, opt-in file removal */}
              <button type="button"
                className="sidebar-library-delete"
                aria-label={t('sidebar.removeLibrary', { name: l.name })}
                title={t('sidebar.removeLibrary', { name: l.name })}
                onClick={e => { e.stopPropagation(); onDeleteRequest({ kind: 'symbol', lib: l }) }}>
                <Icon name="close" size={12} />
              </button>
            </div>
          )
        })}
        {visibleLibraries.length === 0 && (
          <div className="sidebar-empty">{t('sidebar.noLibraries')}</div>
        )}
        {visibleLibraries.length > 0 && filteredLibraries.length === 0 && (
          <div className="sidebar-empty">{t('sidebar.noMatchingLibraries')}</div>
        )}
      </div>
    </div>
  )
}
