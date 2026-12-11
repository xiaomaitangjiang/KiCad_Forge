import type { HostEntry } from '../plugin-host/slot-host.ts'
interface Props {
  activities?: readonly HostEntry[]
  activeId: string
  onSelect(id: string): void
  onOpenSettings(): void
  host?: typeof import('../plugin-host/app-host.ts').appPluginRuntime.host | null
}
import { useTranslation } from 'react-i18next'
import Icon from '../ui/Icon.tsx'
import { Tabs } from '../ui/Tabs.tsx'
import { PluginContributionIcon } from '../plugin-host/slot-host.ts'
import { WORKBENCH_WORKSPACE_VIEW } from './layout.ts'

/**
 * 活动栏独立成 48px 常驻列，不随主侧栏伸缩。
 * 插件入口仍然只来自 sidebar.panel 槽，宿主不认插件 id。
 */
export default function ActivityBar({ activities = [], activeId, onSelect, onOpenSettings, host = null }: Props) {
  const { t } = useTranslation()
  return (
    <Tabs.Root
      value={activeId}
      orientation="vertical"
      onValueChange={(value) => { if (typeof value === 'string') onSelect(value) }}
      render={<Tabs.List className="activitybar" aria-label={t('sidebar.workspaceTitle')} />}
    >
      <Tabs.Tab
        value={WORKBENCH_WORKSPACE_VIEW}
        className={`nav-item activity-item${activeId === WORKBENCH_WORKSPACE_VIEW ? ' selected' : ''}`}
        title={t('sidebar.workspaceTitle')}
      >
        <Icon name="allSymbols" size={14} />
        <span className="activity-label">{t('sidebar.workspaceTitle')}</span>
      </Tabs.Tab>

      {activities.map((entry) => {
        const id = entry.options?.id || entry.id || ''
        return (
          <Tabs.Tab
            key={entry.id}
            value={id}
            className={`nav-item activity-item${activeId === id ? ' selected' : ''}`}
            title={entry.options?.label || entry.id}
          >
            <PluginContributionIcon
              host={host}
              slot="sidebar.panel"
              entry={entry}
              fallback={<Icon name="plugin" size={14} />}
            />
            <span className="activity-label">{entry.options?.label || entry.id}</span>
          </Tabs.Tab>
        )
      })}

      <div className="activitybar-spacer" />
      <button
        type="button"
        className="nav-item activity-item"
        title={t('sidebar.settings')}
        aria-label={t('sidebar.settings')}
        onClick={onOpenSettings}
      >
        <Icon name="gear" size={14} />
        <span className="activity-label">{t('sidebar.settings')}</span>
      </button>
    </Tabs.Root>
  )
}
