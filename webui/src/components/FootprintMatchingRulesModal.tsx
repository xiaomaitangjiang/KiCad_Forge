import { useCallback, useEffect, useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import type {
  FootprintMatchingConfig,
  FootprintMatchingException,
  FootprintMatchingRule,
  FootprintMatchingWeights,
  FootprintPackageAlias,
  SuggestedMatch,
} from '../models/workspace.ts'
import CenterPage from '../workbench/CenterPage.tsx'
import { Modal } from './Dialog.tsx'
import Icon from '../ui/Icon.tsx'

type SectionTab = 'rules' | 'aliases' | 'exceptions' | 'settings'

const WEIGHT_FIELDS: Array<{ key: keyof FootprintMatchingWeights; labelKey: string }> = [
  { key: 'ki_fp_filter', labelKey: 'footprintMatch.weight.ki_fp_filter' },
  { key: 'rule_match', labelKey: 'footprintMatch.weight.rule_match' },
  { key: 'package_token', labelKey: 'footprintMatch.weight.package_token' },
  { key: 'pin_count_exact', labelKey: 'footprintMatch.weight.pin_count_exact' },
  { key: 'name_similarity', labelKey: 'footprintMatch.weight.name_similarity' },
  { key: 'same_component_library', labelKey: 'footprintMatch.weight.same_component_library' },
]

interface Props {
  inline?: boolean
  onClose(): void
  onSaved?(): void
  onOpenAutoMatch?(): void
  toastMsg?(message: string): void
}

function makeId(prefix: string) {
  return `${prefix}-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 6)}`
}

function splitCsv(text: string) {
  return text.split(',').map(s => s.trim()).filter(Boolean)
}

import { notify } from '../stores/dialogStore.ts'
import { Tabs } from '../ui/Tabs.tsx'

export default function FootprintMatchingRulesModal({ inline = false, onClose, onSaved, onOpenAutoMatch, toastMsg = notify }: Props) {
  const { t } = useTranslation()
  const [tab, setTab] = useState<SectionTab>('rules')
  const [loading, setLoading] = useState(true)
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState('')
  const [healthy, setHealthy] = useState(true)
  const [revision, setRevision] = useState(0)
  const [draft, setDraft] = useState<FootprintMatchingConfig | null>(null)
  const [savedSnapshot, setSavedSnapshot] = useState('')
  const [filterText, setFilterText] = useState('')

  // Sample preview state
  const [sampleName, setSampleName] = useState('R_0603')
  const [sampleType, setSampleType] = useState('Resistor')
  const [samplePins, setSamplePins] = useState('2')
  const [sampleFpFilter, setSampleFpFilter] = useState('')
  const [previewBusy, setPreviewBusy] = useState(false)
  const [previewError, setPreviewError] = useState('')
  const [previewMatches, setPreviewMatches] = useState<SuggestedMatch[] | null>(null)

  const dirty = useMemo(
    () => Boolean(draft && JSON.stringify(draft) !== savedSnapshot),
    [draft, savedSnapshot],
  )

  const loadConfig = useCallback(async (reload = false) => {
    setLoading(true)
    setError('')
    try {
      const res = reload ? await api.reloadFootprintMatching() : await api.footprintMatching()
      setHealthy(Boolean(res.healthy))
      setRevision(Number(res.revision || 0))
      if (res.config) {
        setDraft(res.config)
        setSavedSnapshot(JSON.stringify(res.config))
      }
      if (!res.healthy && res.load_error) {
        setError(res.load_error)
      }
    } catch (cause) {
      setError(asApiError(cause).message)
    } finally {
      setLoading(false)
    }
  }, [])

  useEffect(() => { void loadConfig(false) }, [loadConfig])

  async function handleSave() {
    if (!draft || saving) return
    setSaving(true)
    setError('')
    try {
      const res = await api.saveFootprintMatching({ config: draft, expected_revision: revision })
      if (!res.ok) {
        setError(res.error || t('toast.failedUnknown'))
        return
      }
      const nextRev = res.revision ?? (revision + 1)
      const updated = { ...draft, revision: nextRev }
      setRevision(nextRev)
      setHealthy(true)
      setDraft(updated)
      setSavedSnapshot(JSON.stringify(updated))
      toastMsg?.(t('footprintMatch.rulesSaved'))
      onSaved?.()
    } catch (cause) {
      setError(asApiError(cause).message)
    } finally {
      setSaving(false)
    }
  }

  async function handlePreview() {
    if (!draft || previewBusy) return
    setPreviewBusy(true)
    setPreviewError('')
    try {
      const pinsNum = Number.parseInt(samplePins, 10)
      const res = await api.previewFootprintMatching({
        config: draft,
        sample: {
          name: sampleName.trim(),
          component_type: sampleType.trim(),
          pin_count: Number.isFinite(pinsNum) && pinsNum > 0 ? pinsNum : 0,
          ki_fp_filters: sampleFpFilter.trim(),
        },
        limit: 8,
      })
      if (!res.ok) {
        setPreviewError(res.error || t('toast.failedUnknown'))
        setPreviewMatches([])
      } else {
        setPreviewMatches(res.matches || [])
      }
    } catch (cause) {
      setPreviewError(asApiError(cause).message)
      setPreviewMatches([])
    } finally {
      setPreviewBusy(false)
    }
  }

  function updateRule(index: number, patch: Partial<FootprintMatchingRule>) {
    setDraft(prev => {
      if (!prev) return prev
      const rules = prev.rules.map((item, i) => (i === index ? { ...item, ...patch } : item))
      return { ...prev, rules }
    })
  }

  function addRule() {
    setDraft(prev => {
      if (!prev) return prev
      const entry: FootprintMatchingRule = {
        id: makeId('rule'),
        enabled: true,
        priority: 500,
        when: { component_types: [], pin_count_min: 0, pin_count_max: 0, field: 'name', pattern: '', case_sensitive: false },
        prefer_footprint_libs: [],
        footprint_pattern: '',
        exclude_pattern: '',
        score_boost: 0.4,
      }
      return { ...prev, rules: [entry, ...prev.rules] }
    })
  }

  function removeRule(index: number) {
    setDraft(prev => (prev ? { ...prev, rules: prev.rules.filter((_, i) => i !== index) } : prev))
  }

  function updateAlias(index: number, patch: Partial<FootprintPackageAlias>) {
    setDraft(prev => {
      if (!prev) return prev
      const package_aliases = prev.package_aliases.map((item, i) => (i === index ? { ...item, ...patch } : item))
      return { ...prev, package_aliases }
    })
  }

  function addAlias() {
    setDraft(prev => {
      if (!prev) return prev
      const entry: FootprintPackageAlias = {
        id: makeId('alias'),
        enabled: true,
        canonical: 'NEW_PKG',
        patterns: ['\\bNEW_PKG\\b'],
        prefer_footprint_libs: [],
        footprint_prefix: '',
      }
      return { ...prev, package_aliases: [entry, ...prev.package_aliases] }
    })
  }

  function removeAlias(index: number) {
    setDraft(prev => (prev ? { ...prev, package_aliases: prev.package_aliases.filter((_, i) => i !== index) } : prev))
  }

  function updateException(index: number, patch: Partial<FootprintMatchingException>) {
    setDraft(prev => {
      if (!prev) return prev
      const exceptions = prev.exceptions.map((item, i) => (i === index ? { ...item, ...patch } : item))
      return { ...prev, exceptions }
    })
  }

  function addException() {
    setDraft(prev => {
      if (!prev) return prev
      const entry: FootprintMatchingException = {
        id: makeId('exc'),
        enabled: true,
        field: 'name',
        key: 'PART_NAME',
        pin_count: 0,
        target_footprint: '',
      }
      return { ...prev, exceptions: [entry, ...prev.exceptions] }
    })
  }

  function removeException(index: number) {
    setDraft(prev => (prev ? { ...prev, exceptions: prev.exceptions.filter((_, i) => i !== index) } : prev))
  }

  const needle = filterText.trim().toLowerCase()
  const visibleRules = useMemo(() => {
    if (!draft) return []
    return draft.rules
      .map((item, index) => ({ item, index }))
      .filter(({ item }) => !needle || [item.id, item.when.pattern, item.footprint_pattern,
        item.when.component_types.join(' '), item.prefer_footprint_libs.join(' ')].join(' ').toLowerCase().includes(needle))
  }, [draft, needle])

  const visibleAliases = useMemo(() => {
    if (!draft) return []
    return draft.package_aliases
      .map((item, index) => ({ item, index }))
      .filter(({ item }) => !needle || [item.id, item.canonical, item.patterns.join(' '),
        item.prefer_footprint_libs.join(' ')].join(' ').toLowerCase().includes(needle))
  }, [draft, needle])

  const visibleExceptions = useMemo(() => {
    if (!draft) return []
    return draft.exceptions
      .map((item, index) => ({ item, index }))
      .filter(({ item }) => !needle || [item.id, item.key, item.target_footprint].join(' ').toLowerCase().includes(needle))
  }, [draft, needle])

  const content = (
    <>
      <div className="fp-rules-header">
        <Tabs.Root
          value={tab}
          onValueChange={(value) => { if (typeof value === 'string') setTab(value as SectionTab) }}
          render={<Tabs.List className="fp-rules-tabs" />}
        >
          {([
            ['rules', t('footprintMatch.tabRules')],
            ['aliases', t('footprintMatch.tabAliases')],
            ['exceptions', t('footprintMatch.tabExceptions')],
            ['settings', t('footprintMatch.tabSettings')],
          ] as [SectionTab, string][]).map(([id, label]) => (
            <Tabs.Tab key={id} value={id} className={`fp-rules-tab${tab === id ? ' active' : ''}`}>
              {label}
            </Tabs.Tab>
          ))}
        </Tabs.Root>
        <div className="fp-rules-header-actions">
          {onOpenAutoMatch && (
            <button type="button" className="btn-ghost btn-sm" data-testid="fp-rules-open-automatch"
              onClick={onOpenAutoMatch}>
              <Icon name="footprintMatch" size={13} />
              <span>{t('footprintMatch.title')}</span>
            </button>
          )}
          <span className="fp-rules-rev">
            {t('footprintMatch.revision', { revision })}
            {dirty ? ` · ${t('footprintMatch.unsaved')}` : ''}
          </span>
          <button type="button" className="btn btn-sm" onClick={() => void loadConfig(true)} disabled={loading || saving}>
            {t('footprintMatch.reload')}
          </button>
          <button type="button" className="btn-primary btn-sm" data-testid="fp-rules-save"
            onClick={() => void handleSave()} disabled={loading || saving || !draft || !healthy || !dirty}>
            {saving ? t('footprintMatch.saving') : t('footprintMatch.save')}
          </button>
        </div>
      </div>

      {error && <div className="fp-rules-error" role="alert">{error}</div>}

      {loading || !draft ? (
        <div className="fp-match-empty">{t('footprintMatch.loading')}</div>
      ) : (
        <div className="fp-rules-body">
          {tab !== 'settings' && (
            <div className="fp-rules-toolbar">
              <input type="search" className="kf-input fp-rules-filter"
                placeholder={t('footprintMatch.filterRulesPlaceholder')}
                value={filterText} onChange={e => setFilterText(e.target.value)} />
              {tab === 'rules' && (
                <button type="button" className="btn btn-sm" data-testid="fp-rules-add-rule" onClick={addRule}>
                  <Icon name="plus" size={12} /> {t('footprintMatch.addRule')}
                </button>
              )}
              {tab === 'aliases' && (
                <button type="button" className="btn btn-sm" data-testid="fp-rules-add-alias" onClick={addAlias}>
                  <Icon name="plus" size={12} /> {t('footprintMatch.addAlias')}
                </button>
              )}
              {tab === 'exceptions' && (
                <button type="button" className="btn btn-sm" data-testid="fp-rules-add-exception" onClick={addException}>
                  <Icon name="plus" size={12} /> {t('footprintMatch.addException')}
                </button>
              )}
            </div>
          )}

          {tab === 'rules' && (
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
          )}

          {tab === 'aliases' && (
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
          )}

          {tab === 'exceptions' && (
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
          )}

          {tab === 'settings' && (
            <div className="fp-rules-settings">
              <label className="fp-setting-row">
                <span>{t('footprintMatch.minScore')}</span>
                <input type="number" step="0.05" min="0" max="1" className="kf-input fp-num-input"
                  value={draft.settings.min_score}
                  onChange={e => setDraft(prev => prev ? {
                    ...prev,
                    settings: { ...prev.settings, min_score: Number.parseFloat(e.target.value) || 0 },
                  } : prev)} />
              </label>
              <label className="fp-setting-row">
                <span>{t('footprintMatch.epPadDelta')}</span>
                <input type="number" min="0" max="8" className="kf-input fp-num-input"
                  value={draft.settings.allow_ep_pad_delta}
                  onChange={e => setDraft(prev => prev ? {
                    ...prev,
                    settings: { ...prev.settings, allow_ep_pad_delta: Number.parseInt(e.target.value, 10) || 0 },
                  } : prev)} />
              </label>
              <label className="fp-setting-row">
                <span>{t('footprintMatch.topKPerSymbol')}</span>
                <input type="number" min="1" max="50" className="kf-input fp-num-input"
                  data-testid="fp-setting-top-k"
                  value={draft.settings.top_k_per_symbol}
                  onChange={e => setDraft(prev => prev ? {
                    ...prev,
                    settings: { ...prev.settings, top_k_per_symbol: Math.max(1, Number.parseInt(e.target.value, 10) || 1) },
                  } : prev)} />
              </label>
              <label className="fp-setting-row">
                <span>{t('footprintMatch.useFpFilters')}</span>
                <input type="checkbox" checked={draft.settings.use_ki_fp_filters}
                  onChange={e => setDraft(prev => prev ? {
                    ...prev,
                    settings: { ...prev.settings, use_ki_fp_filters: e.target.checked },
                  } : prev)} />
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
                          setDraft(prev => prev ? {
                            ...prev,
                            settings: {
                              ...prev.settings,
                              weights: { ...prev.settings.weights, [key]: Number.isFinite(val) ? val : 0 },
                            },
                          } : prev)
                        }} />
                    </label>
                  ))}
                </div>
              </div>
            </div>
          )}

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
                <input type="text" className="kf-input" value={sampleName} onChange={e => setSampleName(e.target.value)} />
              </label>
              <label>
                <span>{t('inspector.type')}</span>
                <input type="text" className="kf-input" value={sampleType} onChange={e => setSampleType(e.target.value)} />
              </label>
              <label>
                <span>{t('inspector.pinCount')}</span>
                <input type="number" min="0" className="kf-input" value={samplePins} onChange={e => setSamplePins(e.target.value)} />
              </label>
              <label>
                <span>{t('footprintMatch.fpFilterSample')}</span>
                <input type="text" className="kf-input is-mono" value={sampleFpFilter}
                  onChange={e => setSampleFpFilter(e.target.value)} />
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
        </div>
      )}
    </>
  )

  if (inline) {
    return (
      <CenterPage title={t('footprintMatch.rulesTitle')} className="matching-page fp-rules-page">
        {content}
      </CenterPage>
    )
  }

  return (
    <Modal title={t('footprintMatch.rulesTitle')} className="fp-rules-modal" onClose={onClose}>
      {content}
    </Modal>
  )
}
