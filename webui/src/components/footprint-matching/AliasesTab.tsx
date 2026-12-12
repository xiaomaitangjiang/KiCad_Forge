import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import type { FootprintPackageAlias } from '../../models/workspace.ts'
import { splitCsv } from './fields.ts'

interface Props {
  items: FootprintPackageAlias[]
  needle: string
  updateAlias(index: number, patch: Partial<FootprintPackageAlias>): void
  removeAlias(index: number): void
}

export default function AliasesTab({ items, needle, updateAlias, removeAlias }: Props) {
  const { t } = useTranslation()
  const visibleAliases = items
    .map((item, index) => ({ item, index }))
    .filter(({ item }) => !needle || [item.id, item.canonical, item.patterns.join(' '),
      item.prefer_footprint_libs.join(' ')].join(' ').toLowerCase().includes(needle))
  return (
    <div className="fp-rules-list" data-testid="fp-aliases-list">
      {visibleAliases.length === 0 ? (
        <div className="fp-match-empty">{t('footprintMatch.noEntries')}</div>
      ) : visibleAliases.map(({ item, index }) => (
        <div key={item.id} className="fp-rule-card">
          <div className="fp-rule-row">
            <label className="fp-rule-check">
              <input type="checkbox" checked={item.enabled}
                onChange={e => updateAlias(index, { enabled: e.target.checked })} />
              <input type="text" className="kf-input" value={item.canonical}
                aria-label={t('footprintMatch.canonical')}
                onChange={e => updateAlias(index, { canonical: e.target.value })} />
            </label>
            <button type="button" className="btn-ghost btn-sm" aria-label={t('footprintMatch.delete')}
              onClick={() => removeAlias(index)}>
              <Icon name="trash" size={13} />
            </button>
          </div>
          <div className="fp-rule-grid">
            <label>
              <span>{t('footprintMatch.aliasPatterns')}</span>
              <input type="text" className="kf-input is-mono" value={item.patterns.join(', ')}
                onChange={e => updateAlias(index, { patterns: splitCsv(e.target.value) })} />
            </label>
            <label>
              <span>{t('footprintMatch.preferLibs')}</span>
              <input type="text" className="kf-input" value={item.prefer_footprint_libs.join(', ')}
                onChange={e => updateAlias(index, { prefer_footprint_libs: splitCsv(e.target.value) })} />
            </label>
            <label>
              <span>{t('footprintMatch.footprintPrefix')}</span>
              <input type="text" className="kf-input is-mono" value={item.footprint_prefix}
                onChange={e => updateAlias(index, { footprint_prefix: e.target.value })} />
            </label>
          </div>
        </div>
      ))}
    </div>
  )
}
