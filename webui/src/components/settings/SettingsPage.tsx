import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import CenterPage from '../../workbench/CenterPage.tsx'
import Icon from '../../ui/Icon.tsx'
import { Modal } from '../Dialog.tsx'
import { useSettingsActions, type SettingsProps } from './useSettingsActions.ts'
import { LibraryPathsTab } from './LibraryPathsTab.tsx'
import { UtilitiesTab } from './UtilitiesTab.tsx'

export function SettingsModal(props: SettingsProps) {
  const { inline, onClose, compLibraries } = props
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
        <div className="settings-nav" role="tablist" aria-label={t('settings.title')}>
          {['paths','utils'].map(k => (
            <button key={k} type="button" role="tab"
              aria-selected={tab === k}
              data-settings-tab={k}
              className={`settings-nav-btn${tab === k ? ' active' : ''}`}
              onClick={() => setTab(k)}>
              <Icon name={k === 'paths' ? 'folder' : 'wrench'} size={14} />
              <span>{k === 'paths' ? t('settings.libraryPaths') : t('settings.utilities')}</span>
            </button>
          ))}
        </div>
        <div className="settings-body">
          {tab === 'paths' ? <LibraryPathsTab actions={actions} compLibraries={compLibraries} /> : <UtilitiesTab {...props} actions={actions} />}
        </div>
      </div>
      </fieldset>
    </Frame>
  )
}
