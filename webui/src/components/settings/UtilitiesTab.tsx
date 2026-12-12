import { useTranslation } from 'react-i18next'
import { usePluginEntries } from '../../hooks/usePluginEntries.ts'
import { PluginEntry } from '../../plugin-host/slot-host.ts'
import { appPluginRuntime } from '../../plugin-host/app-host.ts'
import Icon from '../../ui/Icon.tsx'
import type { SettingsProps, SettingsActions } from './useSettingsActions.ts'

export function UtilitiesTab({ actions, settings, onOpenTool, workspaceId, dark, onToggleTheme, inline, onClose }: SettingsProps & { actions: SettingsActions }) {
  const { t, i18n } = useTranslation()
  const { busy, resetDatabase, importAll, saveWriteId } = actions
  const settingsEntries = usePluginEntries('settings.section')
  const unownedSettings = settingsEntries.filter(entry => {
    const owner = appPluginRuntime.host.contributionFor(entry)?.pluginId
    return !owner || !appPluginRuntime.loader.hasSettingsSection(owner)
  })
  return (
    <div className="settings-utils-pane">
      {/* Tool entries — moved here from the sidebar */}
      {onOpenTool && (
        <UtilBox title={t('settings.tools')} desc="">
          <div className="settings-util-tools">
            {[
              ['compTypes', t('sidebar.componentTypesMenu')],
              ['footprintMatching', t('settings.footprintMatching')],
            ].map(([key, label]) => (
              <button key={key} type="button" className="btn btn-sm" data-testid={`settings-tool-${key}`}
                onClick={() => { if (!inline) onClose(); onOpenTool(key) }}>{label}</button>
            ))}
          </div>
        </UtilBox>
      )}
      {unownedSettings.map(entry => <PluginEntry key={entry.options.id} host={appPluginRuntime.host}
        slot="settings.section" entry={entry} ownerProps={{ settings, workspaceId: workspaceId || null }} />)}
      <UtilBox title={t('settings.resetDb')} desc={t('settings.resetDbHint')}>
        <button type="button" className="btn-danger-outline btn-sm"
          onClick={resetDatabase}>
          <Icon name="trash" size={13} />
          <span>{t('settings.resetDbButton')}</span>
        </button>
      </UtilBox>
      <UtilBox title={t('settings.reimportAll')} desc={t('settings.reimportHint')}>
        <button type="button" className="btn-primary btn-sm" disabled={!!busy} onClick={importAll}>
          {t('settings.reimportButton')}
        </button>
      </UtilBox>
      <UtilBox title={t('settings.writeKfId')} desc={t('settings.writeKfIdHint')}>
        <label className="settings-checkbox-row">
          <input type="checkbox" checked={!!settings.write_kf_id_to_file}
            onChange={e => saveWriteId(e.target.checked)} />
          <span>{t('settings.writeKfIdEnable')}</span>
        </label>
      </UtilBox>
      <UtilBox title={t('settings.appearance')} desc="">
        <label className="settings-checkbox-row">
          <input type="checkbox" checked={!!dark} onChange={() => onToggleTheme?.()} />
          <span>{t('settings.darkMode')}</span>
        </label>
        <div className="settings-lang-row">
          <span>{t('settings.language')}</span>
          <select className="settings-select kf-select" value={i18n.language} onChange={e => i18n.changeLanguage(e.target.value)}>
            <option value="en">English</option>
            <option value="zh">中文</option>
          </select>
        </div>
      </UtilBox>
      <UtilBox title={t('settings.dbLocation')} desc="%APPDATA%/kicad_forge/meta.db" />
    </div>
  )
}

function UtilBox({ title, desc, children }: React.PropsWithChildren<{ title: string; desc: string }>) {
  return <div className="settings-util-box">
    <strong className="settings-util-title">{title}</strong>
    {desc ? <p className="settings-util-desc">{desc}</p> : null}
    {children}
  </div>
}
