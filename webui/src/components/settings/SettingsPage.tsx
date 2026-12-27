import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import CenterPage from '../../workbench/CenterPage.tsx'
import Icon from '../../ui/Icon.tsx'
import { Tabs } from '../../ui/Tabs.tsx'
import { Modal } from '../Dialog.tsx'
import { useSettingsActions, type SettingsProps } from './useSettingsActions.ts'
import { LibraryPathsTab } from './LibraryPathsTab.tsx'
import { UtilitiesTab } from './UtilitiesTab.tsx'
import { PluginsPanel } from './PluginsPanel.tsx'

export function SettingsModal(props: SettingsProps) {
  const { inline, onClose, compLibraries, plugins = [], loadPlugins, onTogglePlugin } = props
  const actions = useSettingsActions(props)
  const { busy, actionError } = actions
  const { t } = useTranslation()
  const [tab, setTab] = useState('paths')
  const Frame = inline ? CenterPage : Modal
  return (
    <Frame title={t('settings.title')} onClose={onClose}
      className={inline ? 'settings-page settings-modal' : 'settings-modal'}>
      {busy && <p role="status" className="settings-status-msg">
        {t(busy === 'importing' ? 'settings.importingStatus' : 'settings.savingStatus')}
      </p>}
      {actionError && <p role="alert" className="settings-error-msg">
        {actionError}
      </p>}
      <fieldset disabled={!!busy} className="settings-fieldset" aria-busy={!!busy}>
      <div className="settings-layout">
        <Tabs.Root
          value={tab}
          orientation="vertical"
          onValueChange={(value) => { if (typeof value === 'string') setTab(value) }}
          render={<Tabs.List className="settings-nav" aria-label={t('settings.title')} />}
        >
          {['paths', 'plugins', 'utils'].map((k) => (
            <Tabs.Tab
              key={k}
              value={k}
              data-settings-tab={k}
              className={`settings-nav-btn${tab === k ? ' active' : ''}`}
            >
              <Icon name={k === 'paths' ? 'folder' : k === 'plugins' ? 'plugin' : 'wrench'} size={14} />
              <span>{k === 'paths' ? t('settings.libraryPaths') : k === 'plugins' ? t('settings.plugins') : t('settings.utilities')}</span>
            </Tabs.Tab>
          ))}
        </Tabs.Root>
        <div className="settings-body">
          {tab === 'paths' ? <LibraryPathsTab actions={actions} compLibraries={compLibraries} />
            : tab === 'plugins' ? <PluginsPanel plugins={plugins} loadPlugins={loadPlugins}
              onTogglePlugin={onTogglePlugin} settings={props.settings} workspaceId={props.workspaceId} />
            : <UtilitiesTab {...props} actions={actions} />}
        </div>
      </div>
      </fieldset>
    </Frame>
  )
}
