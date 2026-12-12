import type { FieldErrors } from 'react-hook-form'
import { useMemo } from 'react'
import { useForm } from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { useTranslation } from 'react-i18next'
import { createLibraryEditSchema, type LibraryEditValues } from '../../forms/schemas.ts'
import Icon from '../../ui/Icon.tsx'
import type { SettingsActions } from './useSettingsActions.ts'

export function LibraryEditForm({ actions, isNew }: { actions: SettingsActions; isNew: boolean }) {
  const { t } = useTranslation()
  const { editingId, editInitialValues, busy, saveLib, cancelEdit, browseFolder, setActionError } = actions
  const idPrefix = isNew ? 'settings-new-lib' : `settings-edit-lib-${editingId}`

  const requiredMsg = t('toast.required', { label: t('settings.libName') })
  const schema = useMemo(() => createLibraryEditSchema(requiredMsg), [requiredMsg])
  const {
    register,
    handleSubmit,
    setValue,
    formState: { errors },
  } = useForm<LibraryEditValues>({
    defaultValues: editInitialValues,
    resolver: zodResolver(schema),
  })

  const onValid = (values: LibraryEditValues) => {
    setActionError('')
    void saveLib(values)
  }

  const onInvalid = (fieldErrors: FieldErrors<LibraryEditValues>) => {
    setActionError(fieldErrors.name?.message || requiredMsg)
  }

  const nameError = errors.name?.message || ''

  return (
    <form className="settings-lib-form" onSubmit={handleSubmit(onValid, onInvalid)} noValidate>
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
            placeholder={t('settings.namePlaceholder')}
            autoFocus={isNew}
            {...register('name')}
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
            placeholder="D:\KiCad\MyParts\symbols"
            {...register('symbol_path')}
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder((path) => setValue('symbol_path', path, { shouldDirty: true }))}>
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
            placeholder="D:\KiCad\MyParts\footprints.pretty"
            {...register('footprint_path')}
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder((path) => setValue('footprint_path', path, { shouldDirty: true }))}>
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
            placeholder={t('settings.optionalPlaceholder')}
            {...register('model_3d_path')}
          />
          <button type="button" className="btn btn-sm settings-browse-btn"
            onClick={() => browseFolder((path) => setValue('model_3d_path', path, { shouldDirty: true }))}>
            <Icon name="folder" size={13} />
            <span>{t('settings.browse')}</span>
          </button>
        </div>
      </div>
      <div className="settings-form-actions">
        <button type="button" className="btn btn-sm" onClick={cancelEdit}>
          {t('plugin.cancel')}
        </button>
        <button type="submit" className="btn-primary btn-sm" disabled={!!busy}>
          <Icon name={isNew ? 'plus' : 'check'} size={13} />
          <span>{isNew ? t('types.add') : t('types.save')}</span>
        </button>
      </div>
    </form>
  )
}
