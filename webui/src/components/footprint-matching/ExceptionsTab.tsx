import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import type { FootprintMatchingException } from '../../models/workspace.ts'

interface Props {
  items: FootprintMatchingException[]
  needle: string
  updateException(index: number, patch: Partial<FootprintMatchingException>): void
  removeException(index: number): void
}

export default function ExceptionsTab({ items, needle, updateException, removeException }: Props) {
  const { t } = useTranslation()
  const visibleExceptions = items
    .map((item, index) => ({ item, index }))
    .filter(({ item }) => !needle || [item.id, item.key, item.target_footprint].join(' ').toLowerCase().includes(needle))
  return (
    <div className="fp-rules-list" data-testid="fp-exceptions-list">
      {visibleExceptions.length === 0 ? (
        <div className="fp-match-empty">{t('footprintMatch.noEntries')}</div>
      ) : visibleExceptions.map(({ item, index }) => (
        <div key={item.id} className="fp-rule-card">
          <div className="fp-rule-row">
            <label className="fp-rule-check">
              <input type="checkbox" checked={item.enabled}
                onChange={e => updateException(index, { enabled: e.target.checked })} />
              <span>{item.id}</span>
            </label>
            <button type="button" className="btn-ghost btn-sm" aria-label={t('footprintMatch.delete')}
              onClick={() => removeException(index)}>
              <Icon name="trash" size={13} />
            </button>
          </div>
          <div className="fp-rule-grid">
            <label>
              <span>{t('footprintMatch.sourceField')}</span>
              <select className="kf-select" value={item.field}
                onChange={e => updateException(index, { field: e.target.value })}>
                <option value="name">{t('matching.field.name')}</option>
                <option value="value">{t('matching.field.value')}</option>
                <option value="mpn">{t('matching.field.model')}</option>
                <option value="description">{t('matching.field.description')}</option>
              </select>
            </label>
            <label>
              <span>{t('footprintMatch.exactKey')}</span>
              <input type="text" className="kf-input is-mono" value={item.key}
                onChange={e => updateException(index, { key: e.target.value })} />
            </label>
            <label>
              <span>{t('inspector.pinCount')}</span>
              <input type="number" min="0" className="kf-input" value={item.pin_count}
                onChange={e => updateException(index, { pin_count: Number.parseInt(e.target.value, 10) || 0 })} />
            </label>
            <label>
              <span>{t('footprintMatch.targetFootprint')}</span>
              <input type="text" className="kf-input is-mono" value={item.target_footprint}
                onChange={e => updateException(index, { target_footprint: e.target.value })} />
            </label>
          </div>
        </div>
      ))}
    </div>
  )
}
