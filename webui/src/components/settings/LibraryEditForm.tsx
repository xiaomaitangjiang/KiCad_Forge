import { useTranslation } from 'react-i18next';
import Icon from '../../ui/Icon.tsx';
import type { SettingsActions } from './useSettingsActions.ts';

export function LibraryEditForm({ actions, isNew }: { actions: SettingsActions; isNew: boolean }) {
  const { t } = useTranslation()
  const { editingId, busy, draftName, draftSym, draftFp, draftM3d, nameError, setDraftName, setDraftSym, setDraftFp, setDraftM3d, setNameError, saveLib, cancelEdit, browseFolder } = actions
  const idPrefix = isNew ? 'settings-new-lib' : `settings-edit-lib-${editingId}`
  return (
    <div className="settings-lib-form">
      <h4 className="settings-lib-form-title">
        {isNew ? t('settings.addCompLib') : t('settings.editCompLib')}
      </h4>
      <div className="settings-form-row">
        <label htmlFor={`${idPrefix}-name`}>
          {t('settings.libName')}<span className="settings-req" aria-hidden="true">*</span>
        </label>
        <div className="settings-form-control-col">
          <input
            id={`${idPrefix}-name`}
            className={`settings-input${nameError ? ' has-error' : ''}`}
            value={draftName}
            onChange={e => { setDraftName(e.target.value); if (nameError) setNameError('') }}
            placeholder={t('settings.namePlaceholder')}
            autoFocus={isNew}
          />
          {nameError ? <div className="settings-field-error" role="alert">{nameError}</div> : null}
        </div>
      </div>
      <div className="settings-form-row">
        <label htmlFor={`${idPrefix}-sym`}>
          {t('settings.symbolPath')}<span className="settings-req" aria-hidden="true">*</span>
        </label>
        <div className="settings-path-field">
          <input
            id={`${idPrefix}-sym`}
            className="settings-input is-mono"
            value={draftSym}
            onChange={e => setDraftSym(e.target.value)}
            placeholder="D:\KiCad\MyParts\symbols"
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder(setDraftSym)}>
            <Icon name="folder" size={13} />
            <span>{t('settings.browse')}</span>
          </button>
        </div>
        <div className="settings-form-help">{t('settings.symbolPathHint')}</div>
      </div>
      <div className="settings-form-row">
        <label htmlFor={`${idPrefix}-fp`}>{t('settings.footprintPath')}</label>
        <div className="settings-path-field">
          <input
            id={`${idPrefix}-fp`}
            className="settings-input is-mono"
            value={draftFp}
            onChange={e => setDraftFp(e.target.value)}
            placeholder="D:\KiCad\MyParts\footprints.pretty"
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder(setDraftFp)}>
            <Icon name="folder" size={13} />
            <span>{t('settings.browse')}</span>
          </button>
        </div>
        <div className="settings-form-help">{t('settings.footprintPathHint')}</div>
      </div>
      <div className="settings-form-row">
        <label htmlFor={`${idPrefix}-m3d`}>{t('settings.3dPath')}</label>
        <div className="settings-path-field">
          <input
            id={`${idPrefix}-m3d`}
            className="settings-input is-mono"
            value={draftM3d}
            onChange={e => setDraftM3d(e.target.value)}
            placeholder={t('settings.optionalPlaceholder')}
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder(setDraftM3d)}>
            <Icon name="folder" size={13} />
            <span>{t('settings.browse')}</span>
          </button>
        </div>
      </div>
      <div className="settings-form-actions">
        <button type="button" className="btn btn-sm" onClick={cancelEdit}>
          {t('plugin.cancel')}
        </button>
        <button type="button" className="btn-primary btn-sm" disabled={!!busy} onClick={saveLib}>
          <Icon name={isNew ? 'plus' : 'check'} size={13} />
          <span>{isNew ? t('types.add') : t('types.save')}</span>
        </button>
      </div>
    </div>
  )
}
