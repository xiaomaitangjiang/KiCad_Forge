import { useState } from 'react'
import { useMutation } from '@tanstack/react-query'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../../api.ts'
import type { FootprintMatchingConfig } from '../../models/workspace.ts'


export default function SamplePreview({ draft }: { draft: FootprintMatchingConfig }) {
  const { t } = useTranslation()
  const [sample, setSample] = useState({ sampleName: 'R_0603', sampleType: 'Resistor', samplePins: '2', sampleFpFilter: '' })
  const { sampleName, sampleType, samplePins, sampleFpFilter } = sample
  const pins = Number.parseInt(samplePins, 10)
  const payload = { config: draft, sample: {
    name: sampleName.trim(), component_type: sampleType.trim(),
    pin_count: Number.isFinite(pins) && pins > 0 ? pins : 0, ki_fp_filters: sampleFpFilter.trim(),
  }, limit: 8 }
  const preview = useMutation({ mutationFn: (body: typeof payload) => api.previewFootprintMatching(body) })
  const handlePreview = () => preview.mutate(payload)
  const previewBusy = preview.isPending
  const current = JSON.stringify(preview.variables) === JSON.stringify(payload)
  const result = current ? preview.data : undefined
  const previewError = current && preview.error ? asApiError(preview.error).message
    : result && !result.ok ? result.error || t('toast.failedUnknown') : ''
  const previewMatches = result?.ok ? result.matches ?? [] : null
  return (
    <div className="fp-rules-preview">
      <div className="fp-rules-preview-head">
        <h4>{t('footprintMatch.samplePreviewTitle')}</h4>
        <button type="button" className="btn btn-sm" data-testid="fp-rules-run-preview"
          onClick={() => void handlePreview()} disabled={previewBusy}>
          {previewBusy ? t('footprintMatch.matching') : t('footprintMatch.runPreview')}
        </button>
      </div>
      <div className="fp-rule-grid">
        <label>
          <span>{t('matching.field.name')}</span>
          <input type="text" className="kf-input" value={sampleName} onChange={e => setSample({ ...sample, sampleName: e.target.value })} />
        </label>
        <label>
          <span>{t('inspector.type')}</span>
          <input type="text" className="kf-input" value={sampleType} onChange={e => setSample({ ...sample, sampleType: e.target.value })} />
        </label>
        <label>
          <span>{t('inspector.pinCount')}</span>
          <input type="number" min="0" className="kf-input" value={samplePins} onChange={e => setSample({ ...sample, samplePins: e.target.value })} />
        </label>
        <label>
          <span>{t('footprintMatch.fpFilterSample')}</span>
          <input type="text" className="kf-input is-mono" value={sampleFpFilter}
            onChange={e => setSample({ ...sample, sampleFpFilter: e.target.value })} />
        </label>
      </div>
      {previewError && <div className="fp-rules-error">{previewError}</div>}
      {previewMatches !== null && (
        <div className="fp-preview-results" data-testid="fp-rules-preview-results">
          {previewMatches.length === 0 ? (
            <span className="fp-match-muted">{t('inspector.noMatches')}</span>
          ) : previewMatches.map((m, idx) => (
            <div key={`${m.footprint_id || m.footprint}:${idx}`} className="fp-preview-row">
              <span className="is-mono">{m.footprint_ref || m.footprint}</span>
              <span>{m.score ?? 0}%</span>
            </div>
          ))}
        </div>
      )}
    </div>
  )
}
