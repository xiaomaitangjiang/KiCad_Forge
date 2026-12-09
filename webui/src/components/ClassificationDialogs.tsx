import type { Match } from '../models/binding-response.ts'
import type { ClassificationResult, ClassificationRow, RefreshResult, SuggestedMatch } from '../models/workspace.ts'
import type { useSymbolScope } from '../hooks/useSymbolScope.ts'
import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import SymbolScopeSelect from './SymbolScopeSelect.tsx'
import { translateMatchingMessage } from '../lib/typeMatching.ts'
import { Modal } from './Dialog.tsx'

export function ClassifyScopeModal({ model, onStart, onClose }: {model: ReturnType<typeof useSymbolScope>; onStart(): void; onClose(): void}) {
  const { t } = useTranslation()
  return (
    <Modal title={t('toolbar.autoClassify')} onClose={onClose}>
      <SymbolScopeSelect model={model} />
      <p className="classification-note">{t('classifying.scopeHint')}</p>
      {!model.scope && <p role="alert">{t('matching.scopeUnavailable')}</p>}
      <div className="btn-row">
        <button type="button" className="btn-ghost btn-sm" onClick={onClose}>{t('plugin.cancel')}</button>
        <button type="button" className="btn-primary btn-sm" disabled={!model.scope} onClick={onStart}>
          {t('classifying.start')}
        </button>
      </div>
    </Modal>
  )
}

export function ClassifyResultModal({ result, refresh, onRetryRefresh, onClose }: {result: ClassificationResult; refresh?: RefreshResult; onRetryRefresh?(): void; onClose(): void}) {
  const { t } = useTranslation()
  const [name, setName] = useState('')
  const [decision, setDecision] = useState('')
  const [writeStatus, setWriteStatus] = useState('')
  const summary = result?.summary || result
  const rows = result?.details || result?.results || []
  const decisionOf = (row: ClassificationRow) => row.is_protected ? 'protected' : row.status
  const decisionLabel = (value: string) => t(`matching.status.${value}`, { defaultValue: value })
  const writeLabel = (value: string) => t(`matching.writeStatus.${value}`, { defaultValue: value })
  const decisions = [...new Set(rows.map(decisionOf).filter(Boolean))]
  const writeStatuses = [...new Set(rows.map(row => row.write_status).filter((value): value is string => !!value))]
  const keyword = name.trim().toLowerCase()
  const visible = rows.filter(row => (!keyword || (row.name || '').toLowerCase().includes(keyword)) &&
    (!decision || decisionOf(row) === decision) && (!writeStatus || row.write_status === writeStatus))
  const additionalCounts = ['protected_count', 'unmatched', 'conflicts', 'input_too_long', 'evaluation_limited',
    'evaluation_errors', 'source_changed', 'cas_skipped', 'out_of_scope', 'deleted', 'rolled_back', 'not_attempted'] as const
  const sourceLabel = (source: string) => source?.startsWith('classifying.sources.') ? t(source) : source
  return (
    <Modal title={t('inspector.classifyResult')} className="classification-modal" onClose={onClose}>
      {result?.scopeLabel && <p className="classification-note">{t('matching.reportScope', { scope: result.scopeLabel })}</p>}
      <p className="classification-note">
        {result?.error ? t('classifying.partialMatched', { matched: summary?.matched ?? 0, total: summary?.total ?? 0 })
          : t('toast.classified', { matched: summary?.matched ?? 0, total: summary?.total ?? 0 })}
        {summary?.type_updated != null && ` · ${t('inspector.typeUpdated', { count: summary.type_updated })}`}
      </p>
      <dl className="classification-counts">
        {additionalCounts.filter((key, index) => summary?.[key] != null && (index < 2 || (summary[key] ?? 0) > 0))
          .map(key => <div key={key}><dt>{t(`matching.counts.${key}`)}</dt><dd>{summary[key]}</dd></div>)}
      </dl>
      {result?.error && <p role="alert" style={{ fontSize: 12, color: 'var(--red)', whiteSpace: 'pre-wrap' }}>{result.error}</p>}
      {refresh && <div className="type-notice" role="status">
        <span>{t(refresh.discarded ? 'classifying.refreshDiscarded' : refresh.status === 'published' ? 'classifying.refreshPublished'
          : refresh.status === 'pending' ? 'classifying.refreshPending' : 'classifying.refreshRequired')}</span>
        {refresh.details?.filter(item => item.status !== 'published').map(item =>
          <span key={item.source}>{t('classifying.refreshDetail', { source: sourceLabel(item.source),
            reason: item.status === 'superseded' ? t('classifying.refreshSuperseded')
              : translateMatchingMessage(item.errorMessage, t) || item.error || t('classifying.refreshUnpublished') })}</span>)}
        {!refresh.discarded && ['failed', 'superseded'].includes(refresh.status) && onRetryRefresh &&
          <button className="btn-ghost" onClick={onRetryRefresh}>{t('classifying.retryRefresh')}</button>}
      </div>}
      {rows.length > 0 && <div className="classification-filters">
        <input type="search" className="kf-input" aria-label={t('classifying.searchName')}
          placeholder={t('classifying.searchName')} value={name} onChange={event => setName(event.target.value)} />
        <select className="kf-select" aria-label={t('classifying.decision')} value={decision}
          onChange={event => setDecision(event.target.value)}>
          <option value="">{t('classifying.allDecisions')}</option>
          {decisions.map(value => <option key={value} value={value}>{decisionLabel(value)}</option>)}
        </select>
        <select className="kf-select" aria-label={t('classifying.writeState')} value={writeStatus}
          onChange={event => setWriteStatus(event.target.value)}>
          <option value="">{t('classifying.allWriteStates')}</option>
          {writeStatuses.map(value => <option key={value} value={value}>{writeLabel(value)}</option>)}
        </select>
      </div>}
      {rows.length > 0 && <p className="classification-note" role="status">
        {t('classifying.detailCount', { visible: visible.length, count: rows.length })}
        {(summary?.total ?? 0) > rows.length && ` ${t('classifying.truncated', { count: rows.length, total: summary.total })}`}
      </p>}
      {!visible.length && <p className="classification-note">{t(rows.length ? 'classifying.noMatches' : 'classifying.noDetails')}</p>}
      {visible.length > 0 && <div className="classification-table-scroll">
        <table className="classification-table" aria-label={t('inspector.classifyResult')}>
          <thead><tr>
            <th scope="col">{t('app.columnName')}</th>
            <th scope="col">{t('app.columnType')}</th>
            <th scope="col">{t('classifying.decision')}</th>
            <th scope="col">{t('classifying.writeState')}</th>
          </tr></thead>
          <tbody>{visible.map(row => (
            <tr key={row.symbol_id || row.name}>
              <th scope="row">{row.name || t('matching.unnamedSymbol')}
                {(row.write_reason || row.reason) && <details>
                  <summary>{t('classifying.diagnostic')}</summary>
                  {row.reason && <div>{row.reason}</div>}
                  {row.write_reason && row.write_reason !== row.reason && <div>{row.write_reason}</div>}
                </details>}
              </th>
              <td>{row.type || row.type_id || row.candidate_type_id || '—'}</td>
              <td>{decisionOf(row) ? decisionLabel(decisionOf(row)) : '—'}</td>
              <td data-write-status={row.write_status}>{row.write_status ? writeLabel(row.write_status) : '—'}</td>
            </tr>
          ))}</tbody>
        </table>
      </div>}
    </Modal>
  )
}

// ---- Match Suggestions Modal (table: symbol | footprint | score) ----
export function MatchSuggestModal({ matches, onClose }: {matches: SuggestedMatch[]; onClose(): void}) {
  const { t } = useTranslation()
  const rows = matches || []
  return (
    <Modal title={t('inspector.matchSuggestions')} onClose={onClose}>
      <div className="match-head match-row">
        <span>{t('app.symbols')}</span>
        <span>{t('inspector.footprint')}</span>
        <span>{t('inspector.score')}</span>
      </div>
      <div className="modal-results">
        {rows.length === 0 && <div className="search-popover-empty">—</div>}
        {rows.map((m, i) => (
          <div key={i} className="search-popover-item match-row">
            <span className="match-col">{m.symbol}</span>
            <span className="match-col">{m.footprint}</span>
            <span className="match-col" style={{ textAlign: 'right' }}>
              {m.score != null ? `${m.score}%` : '—'}
            </span>
          </div>
        ))}
      </div>
    </Modal>
  )
}

// ---- Per-symbol match suggestions (staged selection + independent confirm) ----
export function SymbolMatchModal({
  symbol, currentFootprint = '', matches, onClose, onPick,
}: {
  symbol: { name?: string }
  currentFootprint?: string
  matches: Match[]
  onClose(): void
  onPick(value: Match): void
}) {
  const { t } = useTranslation()
  const rows = matches || []
  const [staged, setStaged] = useState<Match | null>(null)
  const [confirmOpen, setConfirmOpen] = useState(false)

  const oldLabel = currentFootprint || t('inspector.notAssigned')
  const newLabel = staged ? (staged.footprint_ref || staged.footprint || staged.footprint_id) : ''

  return (
    <>
      <Modal title={t('inspector.matchFor', { name: symbol.name })} onClose={onClose}>
        <div className="match-head match-row two-col">
          <span>{t('inspector.footprint')}</span>
          <span>{t('inspector.score')}</span>
        </div>
        <div className="modal-results">
          {rows.length === 0 && <div className="search-popover-empty">{t('inspector.noMatches')}</div>}
          {rows.map((m, i) => {
            const selected = staged?.footprint_id === m.footprint_id
            const label = m.footprint_ref || m.footprint || m.footprint_id
            return (
              <div
                key={m.footprint_id || i}
                className={`search-popover-item match-row two-col${selected ? ' is-selected' : ''}`}
                data-testid={`symbol-match-${m.footprint_id}`}
                aria-selected={selected}
                onClick={() => setStaged(selected ? null : m)}
              >
                <span className="match-col">{label}</span>
                <span className="match-col" style={{ textAlign: 'right' }}>
                  {selected ? `${t('symbolSettings.selected')} · ` : ''}
                  {m.score != null ? `${m.score}%` : '—'}
                </span>
              </div>
            )
          })}
        </div>
        <div className="modal-actions">
          <button type="button" onClick={onClose}>{t('inspector.close')}</button>
          <button type="button" className="btn-primary" data-testid="symbol-match-apply"
            disabled={!staged} onClick={() => setConfirmOpen(true)}>
            {t('inspector.confirmApply')}
          </button>
        </div>
      </Modal>
      {confirmOpen && staged && (
        <Modal title={t('symbolSettings.confirmTitle')} className="settings-confirm-modal"
          onClose={() => setConfirmOpen(false)}>
          <div className="settings-diff-list">
            <div className="settings-diff-row">
              <span className="settings-diff-label">{t('inspector.bindFootprint')}</span>
              <span className="settings-diff-old is-mono">{oldLabel}</span>
              <span className="settings-diff-arrow" aria-hidden="true">→</span>
              <span className="settings-diff-new is-mono">{newLabel}</span>
            </div>
          </div>
          <div className="btn-row confirm-actions">
            <button type="button" className="btn-ghost" onClick={() => setConfirmOpen(false)}>
              {t('footprintMatch.back')}
            </button>
            <button type="button" className="btn-primary" data-testid="symbol-match-confirm"
              onClick={() => { setConfirmOpen(false); onPick(staged) }}>
              {t('footprintMatch.confirmApply')}
            </button>
          </div>
        </Modal>
      )}
    </>
  )
}
