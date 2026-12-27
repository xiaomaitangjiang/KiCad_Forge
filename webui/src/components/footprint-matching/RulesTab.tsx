import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import type { FootprintMatchingRule } from '../../models/workspace.ts'
import { splitCsv } from './fields.ts'

interface Props {
  items: FootprintMatchingRule[]
  needle: string
  updateRule(index: number, patch: Partial<FootprintMatchingRule>): void
  removeRule(index: number): void
}

export default function RulesTab({ items, needle, updateRule, removeRule }: Props) {
  const { t } = useTranslation()
  const visibleRules = items
    .map((item, index) => ({ item, index }))
    .filter(({ item }) => !needle || [item.id, item.when.pattern, item.footprint_pattern,
      item.when.component_types.join(' '), item.prefer_footprint_libs.join(' ')].join(' ').toLowerCase().includes(needle))
  return (
    <div className="fp-rules-list" data-testid="fp-rules-list">
      {visibleRules.length === 0 ? (
        <div className="fp-match-empty">{t('footprintMatch.noEntries')}</div>
      ) : visibleRules.map(({ item, index }) => (
        <div key={item.id} className="fp-rule-card">
          <div className="fp-rule-row">
            <label className="fp-rule-check">
              <input type="checkbox" checked={item.enabled}
                onChange={e => updateRule(index, { enabled: e.target.checked })} />
              <span>{item.id}</span>
            </label>
            <label className="fp-rule-inline">
              <span>{t('footprintMatch.priority')}</span>
              <input type="number" className="kf-input fp-num-input" value={item.priority}
                onChange={e => updateRule(index, { priority: Number.parseInt(e.target.value, 10) || 0 })} />
            </label>
            <label className="fp-rule-inline">
              <span>{t('footprintMatch.boost')}</span>
              <input type="number" step="0.05" min="0" max="1" className="kf-input fp-num-input" value={item.score_boost}
                onChange={e => updateRule(index, { score_boost: Number.parseFloat(e.target.value) || 0 })} />
            </label>
            <button type="button" className="btn-ghost btn-sm" aria-label={t('footprintMatch.delete')}
              onClick={() => removeRule(index)}>
              <Icon name="trash" size={13} />
            </button>
          </div>
          <div className="fp-rule-grid">
            <label>
              <span>{t('footprintMatch.componentTypes')}</span>
              <input type="text" className="kf-input" value={item.when.component_types.join(', ')}
                onChange={e => updateRule(index, { when: { ...item.when, component_types: splitCsv(e.target.value) } })} />
            </label>
            <label>
              <span>{t('footprintMatch.symbolPattern')}</span>
              <input type="text" className="kf-input is-mono" value={item.when.pattern}
                onChange={e => updateRule(index, { when: { ...item.when, pattern: e.target.value } })} />
            </label>
            <label>
              <span>{t('footprintMatch.preferLibs')}</span>
              <input type="text" className="kf-input" value={item.prefer_footprint_libs.join(', ')}
                onChange={e => updateRule(index, { prefer_footprint_libs: splitCsv(e.target.value) })} />
            </label>
            <label>
              <span>{t('footprintMatch.footprintPattern')}</span>
              <input type="text" className="kf-input is-mono" value={item.footprint_pattern}
                onChange={e => updateRule(index, { footprint_pattern: e.target.value })} />
            </label>
          </div>
          <details className="fp-rule-advanced" data-testid={`fp-rule-advanced-${item.id}`}>
            <summary>{t('footprintMatch.advancedConditions')}</summary>
            <div className="fp-rule-grid fp-rule-advanced-grid">
              <label>
                <span>{t('footprintMatch.sourceField')}</span>
                <select className="kf-select" value={item.when.field || 'name'}
                  onChange={e => updateRule(index, { when: { ...item.when, field: e.target.value } })}>
                  <option value="name">{t('matching.field.name')}</option>
                  <option value="value">{t('matching.field.value')}</option>
                  <option value="mpn">{t('matching.field.model')}</option>
                  <option value="description">{t('matching.field.description')}</option>
                </select>
              </label>
              <label>
                <span>{t('footprintMatch.pinCountMin')}</span>
                <input type="number" min="0" className="kf-input" value={item.when.pin_count_min}
                  onChange={e => updateRule(index, {
                    when: { ...item.when, pin_count_min: Math.max(0, Number.parseInt(e.target.value, 10) || 0) },
                  })} />
              </label>
              <label>
                <span>{t('footprintMatch.pinCountMax')}</span>
                <input type="number" min="0" className="kf-input" value={item.when.pin_count_max}
                  onChange={e => updateRule(index, {
                    when: { ...item.when, pin_count_max: Math.max(0, Number.parseInt(e.target.value, 10) || 0) },
                  })} />
              </label>
              <label>
                <span>{t('footprintMatch.excludePattern')}</span>
                <input type="text" className="kf-input is-mono" value={item.exclude_pattern}
                  onChange={e => updateRule(index, { exclude_pattern: e.target.value })} />
              </label>
            </div>
            <label className="fp-rule-inline fp-rule-case-check">
              <input type="checkbox" checked={item.when.case_sensitive}
                onChange={e => updateRule(index, { when: { ...item.when, case_sensitive: e.target.checked } })} />
              <span>{t('footprintMatch.caseSensitive')}</span>
            </label>
          </details>
        </div>
      ))}
    </div>
  )
}
