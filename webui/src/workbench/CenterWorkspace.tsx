import type { Direction } from './center-tree.ts'
export interface CenterTab { id: string; label: string; icon?: React.ReactNode; closable?: boolean }
export type Breadcrumb = (string | {label: string; page?: string})[]
interface Props {
  groupId: string; tabs?: CenterTab[]; activeId: string | null; canBack?: boolean
  onSelect?(key: string): void; onClose?(key: string): void; onBack?(): void; onOpenHome?(): void
  breadcrumb?: Breadcrumb; breadcrumbTrailing?: React.ReactNode
  onSplit?(direction: Direction): void; onMoveNext?(): void; canSplit?: boolean; canMoveNext?: boolean
}
import { useTranslation } from 'react-i18next'
import { Menu } from '../ui/Menu.tsx'
import { getOverlayPortalContainer } from '../ui/portal.ts'
import { Tabs } from '../ui/Tabs.tsx'

// 中心区外壳：页签、面包屑和返回只处理页面身份，不持有页面业务状态。
export default function CenterWorkspace({
  tabs = [], activeId, onSelect, onClose, onBack, onOpenHome, canBack = false,
  breadcrumb = [], breadcrumbTrailing = null, children,
  groupId, onSplit, onMoveNext, canSplit = false, canMoveNext = false,
}: React.PropsWithChildren<Props>) {
  const { t } = useTranslation()
  const current = tabs.find(tab => tab.id === activeId)
  return (
    <div className="center-workspace">
      <Tabs.Root
        value={activeId}
        onValueChange={(value) => { if (typeof value === 'string') onSelect?.(value) }}
        render={<Tabs.List className="center-tabbar" aria-label={t('workbench.centerTabs')} data-center-group-tabbar={groupId || undefined} />}
      >
        <button type="button" className="center-back" onClick={onBack} disabled={!canBack}
          aria-label={t('workbench.back')} title={t('workbench.back')}>
          <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2" aria-hidden="true">
            <path d="M15 18l-6-6 6-6" />
          </svg>
        </button>
        <div className="center-tabs">
          {tabs.map((tab) => (
            <div key={tab.id} className={`center-tab${tab.id === activeId ? ' active' : ''}`} draggable
              onDragStart={(event) => {
                event.dataTransfer.setData('text/plain', tab.id)
                event.dataTransfer.effectAllowed = 'move'
              }}>
              <Tabs.Tab value={tab.id} className="center-tab-label" title={tab.label}
                onClick={() => { if (tab.id === activeId) onSelect?.(tab.id) }}>
                {tab.icon}{tab.label}
              </Tabs.Tab>
              {tab.closable && (
                <button type="button" className="center-tab-close" data-center-tab-close={tab.id}
                  aria-label={t('workbench.closeTab', { name: tab.label })}
                  title={t('workbench.closeTab', { name: tab.label })}
                  onClick={(event) => { event.stopPropagation(); onClose?.(tab.id) }}>
                  <svg width="12" height="12" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2" aria-hidden="true">
                    <line x1="18" y1="6" x2="6" y2="18" /><line x1="6" y1="6" x2="18" y2="18" />
                  </svg>
                </button>
              )}
            </div>
          ))}
          {tabs.length === 0 && <span className="center-group-empty-label">{t('workbench.emptyGroup')}</span>}
        </div>
        <div className="center-group-menu" data-center-group-menu={groupId || ''}>
          <Menu.Root modal={false}>
            <Menu.Trigger className="center-group-menu-trigger" aria-label={t('workbench.groupMenu')} title={t('workbench.groupMenu')}>
              <svg width="14" height="14" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2" aria-hidden="true">
                <circle cx="12" cy="5" r="1" /><circle cx="12" cy="12" r="1" /><circle cx="12" cy="19" r="1" />
              </svg>
            </Menu.Trigger>
            <Menu.Portal container={getOverlayPortalContainer()}>
              <Menu.Positioner align="end" sideOffset={4} style={{ zIndex: 60 }}>
                <Menu.Popup className="center-group-menu-popover">
                  <Menu.Item nativeButton render={<button type="button" />} data-center-split="row" disabled={!canSplit} onClick={() => onSplit?.('row')}>
                    {t('workbench.splitRight')}
                  </Menu.Item>
                  <Menu.Item nativeButton render={<button type="button" />} data-center-split="column" disabled={!canSplit} onClick={() => onSplit?.('column')}>
                    {t('workbench.splitDown')}
                  </Menu.Item>
                  <Menu.Item nativeButton render={<button type="button" />} data-center-move-next disabled={!canMoveNext} onClick={() => onMoveNext?.()}>
                    {t('workbench.moveToNextGroup')}
                  </Menu.Item>
                </Menu.Popup>
              </Menu.Positioner>
            </Menu.Portal>
          </Menu.Root>
        </div>
      </Tabs.Root>
      {(breadcrumb.length > 0 || breadcrumbTrailing) && (
        <nav className="center-breadcrumb" aria-label={t('workbench.breadcrumb')}>
          <div className="center-breadcrumb-trail">
            {breadcrumb.map((item, index) => {
              const label = typeof item === 'string' ? item : item?.label
              const page = typeof item === 'object' ? item?.page : undefined
              const last = index === breadcrumb.length - 1
              return (
                <span key={`${page || label}:${index}`} className={last ? 'current' : ''}>
                  {index > 0 && <span className="center-breadcrumb-sep" aria-hidden="true">/</span>}
                  {!last && page ? (
                    <button type="button" className="center-breadcrumb-link" onClick={() => onSelect?.(page)}>{label}</button>
                  ) : label}
                </span>
              )
            })}
          </div>
          {breadcrumbTrailing ? (
            <div className="center-breadcrumb-trailing">{breadcrumbTrailing}</div>
          ) : null}
        </nav>
      )}
      <div className="center-page" role="tabpanel" aria-label={current?.label || ''}>
        {current ? children : (
          <div className="center-group-placeholder">
            <p>{t('workbench.emptyGroupHint')}</p>
            <button type="button" className="center-group-empty-action"
              data-testid="center-empty-open-home" onClick={() => onOpenHome?.()}>
              {t('workbench.openHome')}
            </button>
          </div>
        )}
      </div>
    </div>
  )
}
