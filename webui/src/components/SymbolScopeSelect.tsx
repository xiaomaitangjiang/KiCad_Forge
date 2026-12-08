import type { useSymbolScope } from '../hooks/useSymbolScope.ts'
import { useTranslation } from 'react-i18next'

export default function SymbolScopeSelect({ model, onChange = model.setSelection, disabled }: { model: ReturnType<typeof useSymbolScope>; onChange?: (value: string) => void; disabled?: boolean }) {
  const { t } = useTranslation()
  const { all, scope, selected, packageScopes, libraryScopes } = model
  return <label className="matching-db-scope">{t('matching.databaseScope')}
    <select className="kf-select" value={selected} disabled={disabled}
      onChange={event => onChange(event.target.value)}>
      {!scope && <option value={selected} disabled>{t('matching.scopeUnavailable')}</option>}
      <option value={all.key}>{all.label}</option>
      <optgroup label={t('matching.packageScopes')}>
        {packageScopes.map(item => <option key={item.key} value={item.key}>{item.label}</option>)}
      </optgroup>
      <optgroup label={t('matching.libraryScopes')}>
        {libraryScopes.map(item => <option key={item.key} value={item.key}>{item.label}</option>)}
      </optgroup>
    </select>
  </label>
}
