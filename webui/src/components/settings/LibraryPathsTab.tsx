import type { ComponentLibrary } from '../../models/workspace.ts'
import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import type { SettingsActions } from './useSettingsActions.ts'
import { LibraryEditForm } from './LibraryEditForm.tsx'

export function LibraryPathsTab({ actions, compLibraries }: { actions: SettingsActions; compLibraries: ComponentLibrary[] }) {
  const { t } = useTranslation()
  const { editingId, busy, startEdit, toggleLock, removeLib, startNew, importAll } = actions
  return (
    <div className="settings-paths-pane">
      <p className="settings-intro">{t('settings.compLibHint')}</p>
      <div className="settings-path-hints">
        <p>{t('settings.symbolPathHint')}</p>
        <p>{t('settings.footprintPathHint')}</p>
      </div>
      <div className="settings-notice-warning" role="note">
        <Icon name="lock" size={14} className="settings-notice-icon" />
        <span>{t('settings.standardLibraryGuard')}</span>
      </div>

      {/* Existing component libraries */}
      {compLibraries.map(lib => (
        <div key={lib.id} className={`settings-lib-card${editingId === lib.id ? ' is-editing' : ''}`}>
          {editingId === lib.id ? (
            <LibraryEditForm key={lib.id} actions={actions} isNew={false} />
          ) : (
            <>
              <div className="settings-lib-head">
                <Icon name={lib.locked ? 'lock' : (lib.id === 'default' ? 'star' : 'package')} size={14} className="settings-lib-kind-icon" />
                <span className="settings-lib-name" title={lib.name}>{lib.name}</span>
                <div className="settings-lib-badges">
                  {lib.is_protected && (
                    <span className="settings-pill is-warn">
                      <Icon name="lock" size={11} />
                      <span>{t('settings.protectedBadge')}</span>
                    </span>
                  )}
                  {lib.id === 'default' && (
                    <span className="settings-pill">{t('settings.defaultBadge')}</span>
                  )}
                </div>
                <div className="settings-lib-ops">
                  <button type="button" className="icon-btn"
                    disabled={!!lib.is_protected}
                    onClick={() => toggleLock(lib)}
                    aria-label={lib.is_protected ? t('settings.officialLocked') : t(lib.locked ? 'settings.unlock' : 'settings.lock')}
                    title={lib.is_protected ? t('settings.officialLocked') : t(lib.locked ? 'settings.unlock' : 'settings.lock')}>
                    <Icon name={lib.locked ? 'lock' : 'unlock'} size={14} />
                  </button>
                  <button type="button" className="icon-btn"
                    disabled={!!lib.locked}
                    onClick={() => startEdit(lib)}
                    aria-label={t('types.edit')}
                    title={lib.locked ? t('toast.locked') : t('types.edit')}>
                    <Icon name="edit" size={14} />
                  </button>
                  <button type="button" className="icon-btn icon-btn-danger"
                    onClick={() => removeLib(lib)}
                    aria-label={t('types.remove')}
                    title={t('types.remove')}>
                    <Icon name="trash" size={14} />
                  </button>
                </div>
              </div>
              <div className="settings-lib-paths">
                {lib.symbol_path && (
                  <div className="settings-lib-path-row">
                    <Icon name="chip" size={13} className="settings-path-icon" />
                    <span className="settings-path-label">{t('settings.symbol')}</span>
                    <span className="settings-path-val" title={lib.symbol_path}>{lib.symbol_path}</span>
                  </div>
                )}
                {lib.footprint_path && lib.footprint_path !== lib.symbol_path && (
                  <div className="settings-lib-path-row">
                    <Icon name="footprint" size={13} className="settings-path-icon" />
                    <span className="settings-path-label">{t('settings.footprint')}</span>
                    <span className="settings-path-val" title={lib.footprint_path}>{lib.footprint_path}</span>
                  </div>
                )}
                {lib.model_3d_path && (
                  <div className="settings-lib-path-row">
                    <Icon name="cube" size={13} className="settings-path-icon" />
                    <span className="settings-path-label">{t('settings.3d')}</span>
                    <span className="settings-path-val" title={lib.model_3d_path}>{lib.model_3d_path}</span>
                  </div>
                )}
                {!lib.symbol_path && !lib.footprint_path && !lib.model_3d_path && (
                  <div className="settings-no-paths">{t('settings.noPaths')}</div>
                )}
              </div>
            </>
          )}
        </div>
      ))}

      {/* "Add New Library" button or inline form */}
      {editingId === 'new' ? (
        <LibraryEditForm key="new" actions={actions} isNew />
      ) : (
        <button type="button" className="settings-add-lib-btn"
          onClick={startNew}>
          <Icon name="plus" size={14} />
          <span>{t('settings.addCompLib')}</span>
        </button>
      )}

      {/* Import button */}
      {!editingId && (
        <div className="btn-row settings-import-row">
          <button type="button" className="btn-primary" disabled={!!busy} onClick={importAll}>
            <Icon name="upload" size={14} />
            <span>{t('settings.saveImport')}</span>
          </button>
        </div>
      )}
    </div>
  )
}
