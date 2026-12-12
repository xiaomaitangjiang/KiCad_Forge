import { useTranslation } from 'react-i18next'
import type { UseFormSetValue } from 'react-hook-form'
import type { FootprintMatchingConfig, FootprintMatchingWeights } from '../../models/workspace.ts'

const WEIGHT_FIELDS: Array<{ key: keyof FootprintMatchingWeights; labelKey: string }> = [
  { key: 'ki_fp_filter', labelKey: 'footprintMatch.weight.ki_fp_filter' },
  { key: 'rule_match', labelKey: 'footprintMatch.weight.rule_match' },
  { key: 'package_token', labelKey: 'footprintMatch.weight.package_token' },
  { key: 'pin_count_exact', labelKey: 'footprintMatch.weight.pin_count_exact' },
  { key: 'name_similarity', labelKey: 'footprintMatch.weight.name_similarity' },
  { key: 'same_component_library', labelKey: 'footprintMatch.weight.same_component_library' },
]

export default function SettingsTab({ draft, setValue }: {
  draft: FootprintMatchingConfig; setValue: UseFormSetValue<FootprintMatchingConfig>
}) {
  const { t } = useTranslation()
  return (
    <div className="fp-rules-settings">
      <label className="fp-setting-row">
        <span>{t('footprintMatch.minScore')}</span>
        <input type="number" step="0.05" min="0" max="1" className="kf-input fp-num-input"
          value={draft.settings.min_score}
          onChange={e => setValue('settings.min_score', Number.parseFloat(e.target.value) || 0, { shouldDirty: true })} />
      </label>
      <label className="fp-setting-row">
        <span>{t('footprintMatch.epPadDelta')}</span>
        <input type="number" min="0" max="8" className="kf-input fp-num-input"
          value={draft.settings.allow_ep_pad_delta}
          onChange={e => setValue('settings.allow_ep_pad_delta', Number.parseInt(e.target.value, 10) || 0, { shouldDirty: true })} />
      </label>
      <label className="fp-setting-row">
        <span>{t('footprintMatch.topKPerSymbol')}</span>
        <input type="number" min="1" max="50" className="kf-input fp-num-input"
          data-testid="fp-setting-top-k"
          value={draft.settings.top_k_per_symbol}
          onChange={e => setValue('settings.top_k_per_symbol', Math.max(1, Number.parseInt(e.target.value, 10) || 1), { shouldDirty: true })} />
      </label>
      <label className="fp-setting-row">
        <span>{t('footprintMatch.useFpFilters')}</span>
        <input type="checkbox" checked={draft.settings.use_ki_fp_filters}
          onChange={e => setValue('settings.use_ki_fp_filters', e.target.checked, { shouldDirty: true })} />
      </label>
      <div className="fp-weights-section" data-testid="fp-settings-weights">
        <h4>{t('footprintMatch.weightsTitle')}</h4>
        <div className="fp-weights-grid">
          {WEIGHT_FIELDS.map(({ key, labelKey }) => (
            <label key={key} className="fp-setting-row">
              <span>{t(labelKey)}</span>
              <input type="number" step="0.05" min="0" max="1" className="kf-input fp-num-input"
                data-testid={`fp-weight-${key}`}
                value={draft.settings.weights?.[key] ?? 0}
                onChange={e => {
                  const val = Number.parseFloat(e.target.value)
                  setValue('settings.weights', { ...draft.settings.weights, [key]: Number.isFinite(val) ? val : 0 }, { shouldDirty: true })
                }} />
            </label>
          ))}
        </div>
      </div>
    </div>
  )
}
