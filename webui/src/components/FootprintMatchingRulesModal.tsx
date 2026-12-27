import { useState } from 'react'
import { useForm, useFieldArray } from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query'
import { queryKeys } from '../queries/queryKeys.ts'
import { footprintMatchingConfigSchema } from '../forms/schemas.ts'
import RulesTab from './footprint-matching/RulesTab.tsx'
import AliasesTab from './footprint-matching/AliasesTab.tsx'
import ExceptionsTab from './footprint-matching/ExceptionsTab.tsx'
import SettingsTab from './footprint-matching/SettingsTab.tsx'
import SamplePreview from './footprint-matching/SamplePreview.tsx'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import type {
  FootprintMatchingConfig,
  FootprintMatchingException,
  FootprintMatchingRule,
  FootprintMatchingState,
  FootprintPackageAlias,
} from '../models/workspace.ts'
import CenterPage from '../workbench/CenterPage.tsx'
import { Modal } from './Dialog.tsx'
import Icon from '../ui/Icon.tsx'
type SectionTab = 'rules' | 'aliases' | 'exceptions' | 'settings'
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

import { notify } from '../stores/dialogStore.ts'
import { Tabs } from '../ui/Tabs.tsx'


export default function FootprintMatchingRulesModal(props: Props) {
  const { t } = useTranslation()
  const { inline, onClose } = props
  const query = useQuery({
    queryKey: queryKeys.footprintMatching,
    queryFn: ({ signal }) => api.footprintMatching(signal),
    gcTime: 0,
  })
  const content = query.data
    ? <FootprintMatchingForm {...props} initial={query.data} />
    : query.error ? <div role="alert">{asApiError(query.error).message}
      <button type="button" onClick={() => void query.refetch()}>{t('footprintMatch.reload')}</button>
    </div> : <div className="fp-match-empty">{t('footprintMatch.loading')}</div>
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
function FootprintMatchingForm({ initial, onSaved, onOpenAutoMatch, toastMsg = notify }: Props & { initial: FootprintMatchingState }) {
  const { t } = useTranslation()
  const client = useQueryClient()
  const [baseline, setBaseline] = useState(initial)
  const [tab, setTab] = useState<SectionTab>('rules')
  const [filterText, setFilterText] = useState('')
  const needle = filterText.trim().toLowerCase()
  const { revision, healthy } = baseline
  const { control, reset, setValue, watch, handleSubmit, formState: { isDirty: dirty, errors } } = useForm<FootprintMatchingConfig>({
    defaultValues: initial.config ?? undefined,
    resolver: zodResolver(footprintMatchingConfigSchema, undefined, { raw: true }),
  })
  const values = watch()
  const draft = baseline.config ? values : null
  function adopt(next: FootprintMatchingState) {
    if (!next.config) return
    reset(next.config)
    setBaseline(next)
    client.setQueryData(queryKeys.footprintMatching, next)
  }
  const reload = useMutation({
    mutationFn: async () => {
      const next = await api.reloadFootprintMatching()
      if (!next.healthy || !next.config) throw new Error(next.load_error || next.error || t('toast.failedUnknown'))
      return next
    },
    onSuccess: adopt,
  })
  const save = useMutation({
    mutationFn: async (config: FootprintMatchingConfig) => {
      const result = await api.saveFootprintMatching({ config, expected_revision: revision })
      if (!result.ok) throw new Error(result.error || t('toast.failedUnknown'))
      const next = result.revision ?? revision + 1
      return { ...baseline, revision: next, config: { ...config, revision: next }, healthy: true, load_error: '' }
    },
    onSuccess(next) {
      adopt(next)
      toastMsg(t('footprintMatch.rulesSaved'))
      onSaved?.()
    },
  })
  const saving = save.isPending
  const loading = reload.isPending
  const failure = save.error ?? reload.error
  const error = failure ? asApiError(failure).message : baseline.load_error ||
    (Object.keys(errors).length ? t('settings.invalidResponse') : '')
  function loadConfig() {
    if (dirty && !window.confirm(t('footprintMatch.unsaved') + ' · ' + t('symbolSettings.discardConfirm') + '?')) return
    save.reset()
    reload.mutate()
  }
  const handleSave = handleSubmit(config => {
    reload.reset()
    save.mutate(config)
  })
  const rules = useFieldArray({ control, name: 'rules', keyName: "rowKey" })
  function addRule() {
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
    rules.prepend(entry)
  }
  const aliases = useFieldArray({ control, name: 'package_aliases', keyName: "rowKey" })
  function addAlias() {
    const entry: FootprintPackageAlias = {
      id: makeId('alias'),
      enabled: true,
      canonical: 'NEW_PKG',
      patterns: ['\\bNEW_PKG\\b'],
      prefer_footprint_libs: [],
      footprint_prefix: '',
    }
    aliases.prepend(entry)
  }
  const exceptions = useFieldArray({ control, name: 'exceptions', keyName: "rowKey" })
  function addException() {
    const entry: FootprintMatchingException = {
      id: makeId('exc'),
      enabled: true,
      field: 'name',
      key: 'PART_NAME',
      pin_count: 0,
      target_footprint: '',
    }
    exceptions.prepend(entry)
  }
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
          <button type="button" className="btn btn-sm" onClick={() => void loadConfig()} disabled={loading || saving}>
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
        <div className="fp-rules-body" inert={saving}>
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
            <RulesTab items={draft.rules} needle={needle} removeRule={rules.remove}
              updateRule={(index, patch) => setValue(`rules.${index}`, { ...draft.rules[index], ...patch }, { shouldDirty: true })} />
          )}
          {tab === 'aliases' && (
            <AliasesTab items={draft.package_aliases} needle={needle} removeAlias={aliases.remove}
              updateAlias={(index, patch) => setValue(`package_aliases.${index}`, { ...draft.package_aliases[index], ...patch }, { shouldDirty: true })} />
          )}
          {tab === 'exceptions' && (
            <ExceptionsTab items={draft.exceptions} needle={needle} removeException={exceptions.remove}
              updateException={(index, patch) => setValue(`exceptions.${index}`, { ...draft.exceptions[index], ...patch }, { shouldDirty: true })} />
          )}
          {tab === 'settings' && <SettingsTab draft={draft} setValue={setValue} />}
          <SamplePreview draft={draft} />
        </div>
      )}
    </>
  )
  return content
}
