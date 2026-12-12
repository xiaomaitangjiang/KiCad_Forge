import { useMutation, useQuery } from '@tanstack/react-query'
import { queryKeys } from '../queries/queryKeys.ts'
import { useReducer, useMemo, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { useSymbolScope } from '../hooks/useSymbolScope.ts'
import { useGraphicPreviewQuery } from '../queries/useGraphicPreviewQuery.ts'
import type { ComponentLibrary, SuggestedMatch, SymbolLibrary } from '../models/workspace.ts'
import { Modal } from './Dialog.tsx'
import SymbolScopeSelect from './SymbolScopeSelect.tsx'
import FootprintMatchingRulesModal from './FootprintMatchingRulesModal.tsx'
import Icon from '../ui/Icon.tsx'
import { notify } from '../stores/dialogStore.ts'

interface Props {
  packages: ComponentLibrary[]
  libraries: SymbolLibrary[]
  activePackageId: string
  activeLibraryId?: string
  onClose(): void
  onApplied(): void
  onOpenRules?(): void
  toastMsg?(message: string): void
}

function FootprintMiniPreview({ footprintId, title }: { footprintId: string; title: string }) {
  const { t } = useTranslation()
  const { url: src, error } = useGraphicPreviewQuery(
    `/api/footprints/${encodeURIComponent(footprintId)}/graphics?format=svg`,
  )
  const failed = error !== null

  return (
    <div className="fp-match-preview-box" data-testid={`fp-match-preview-${footprintId}`}>
      {failed ? (
        <span className="fp-match-muted">{t('inspector.footprintPreviewError')}</span>
      ) : src ? (
        <img src={src} alt={title} />
      ) : (
        <span className="fp-match-muted">{t('footprintMatch.loading')}</span>
      )}
    </div>
  )
}

function formatReasonBadge(reason: string, t: (key: string, opts?: Record<string, unknown>) => string) {
  if (reason === 'ki_fp_filter') return t('footprintMatch.reason.fpFilter')
  if (reason === 'pin_count_exact') return t('footprintMatch.reason.pinExact')
  if (reason === 'pin_count_ep') return t('footprintMatch.reason.pinEp')
  if (reason === 'name_similarity') return t('footprintMatch.reason.nameSim')
  if (reason === 'same_component_library') return t('footprintMatch.reason.sameLib')
  if (reason.startsWith('exception:')) return t('footprintMatch.reason.exception')
  if (reason.startsWith('rule:')) return t('footprintMatch.reason.rule')
  if (reason.startsWith('alias:')) return reason.slice(6)
  return reason
}

const EMPTY_MATCHES: SuggestedMatch[] = []

export default function AutoFootprintMatchModal({
  packages, libraries, activePackageId, activeLibraryId = '', onClose, onApplied, onOpenRules, toastMsg = notify,
}: Props) {
  const { t } = useTranslation()
  const scopeModel = useSymbolScope(packages, libraries, activePackageId, t, activeLibraryId)
  const [minScorePct, setMinScorePct] = useState(0)
  const [search, setSearch] = useState('')
  const [selectedIds, setSelectedIds] = useState<Set<string>>(() => new Set())

  const scopeKey = scopeModel.scope?.key ?? ''
  const query = useQuery({
    queryKey: queryKeys.autoMatch(scopeKey),
    queryFn: ({ signal }) => api.autoMatch({ ...scopeModel.scope?.params, limit: 300 }, signal),
    gcTime: 0,
  })
  const matches = query.isError ? EMPTY_MATCHES : query.data ?? EMPTY_MATCHES
  const loading = query.isFetching
  const error = query.error ? asApiError(query.error).message : ''
  const runMatch = query.refetch
  const initial = { scopeKey, updated: query.dataUpdatedAt, previewRowKey: null as string | null,
    showConfirm: false, showRules: false }
  const [view, patch] = useReducer(
    (state: typeof initial, change: Partial<typeof initial>) => ({ ...state, ...change }), initial,
  )
  if (scopeKey !== view.scopeKey || query.dataUpdatedAt !== view.updated) {
    patch({ ...initial, showRules: view.showRules })
    setSelectedIds(new Set())
  }
  const { previewRowKey, showConfirm, showRules } = view

  const visibleMatches = useMemo(() => {
    const q = search.trim().toLowerCase()
    return matches.filter(item => {
      if ((item.score ?? 0) < minScorePct) return false
      if (!q) return true
      const hay = `${item.symbol} ${item.footprint_ref || item.footprint} ${item.library_name || ''}`.toLowerCase()
      return hay.includes(q)
    })
  }, [matches, minScorePct, search])

  const selectableMatches = visibleMatches.filter(m => Boolean(m.symbol_id && m.footprint_id) && !m.locked && m.footprint_status === 'available')

  const allSelected = selectableMatches.length > 0 &&
    selectableMatches.every(m => m.symbol_id && selectedIds.has(m.symbol_id))

  const selectedItems = matches.filter(m => m.symbol_id && m.footprint_id && !m.locked && selectedIds.has(m.symbol_id))

  function toggleOne(symbolId: string) {
    setSelectedIds(prev => {
      const next = new Set(prev)
      if (next.has(symbolId)) next.delete(symbolId)
      else next.add(symbolId)
      return next
    })
  }

  function toggleAll() {
    setSelectedIds(prev => {
      const next = new Set(prev)
      if (allSelected) {
        for (const item of selectableMatches) if (item.symbol_id) next.delete(item.symbol_id)
      } else {
        for (const item of selectableMatches) if (item.symbol_id) next.add(item.symbol_id)
      }
      return next
    })
  }

  const { mutate: applyMatches, isPending: applying } = useMutation({
    mutationFn: async (items: SuggestedMatch[]) => {
      let succeeded = 0
      let skipped = 0
      let failed = 0
      for (const item of items) {
        if (!item.symbol_id || !item.footprint_id || item.locked) {
          skipped += 1
          continue
        }
        try {
          const res = await api.bindFootprint(item.symbol_id, item.footprint_id) as { ok?: boolean }
          if (res?.ok !== false) succeeded += 1
          else failed += 1
        } catch {
          failed += 1
        }
      }
      return { succeeded, skipped, failed }
    },
    onSuccess({ succeeded, skipped, failed }) {
      patch({ showConfirm: false })
      toastMsg(t('footprintMatch.applySummary', { succeeded, skipped, failed }))
      if (succeeded) {
        onApplied()
        void runMatch()
      }
    },
  })
  function confirmApply() {
    if (!applying && !loading && selectedItems.length) applyMatches(selectedItems)
  }

  return (
    <>
      <Modal title={t('footprintMatch.title')} className="fp-match-modal" onClose={onClose}>
        <div className="fp-match-controls">
          <SymbolScopeSelect model={scopeModel} disabled={loading || applying} />
          <select
            className="kf-select fp-match-score-select"
            aria-label={t('footprintMatch.minConfidence')}
            value={minScorePct}
            onChange={e => setMinScorePct(Number(e.target.value))}
          >
            <option value={0}>{t('footprintMatch.confidenceAll')}</option>
            <option value={50}>≥ 50%</option>
            <option value={70}>≥ 70%</option>
            <option value={85}>≥ 85%</option>
          </select>
          <input
            type="search"
            className="kf-input fp-match-search"
            placeholder={t('footprintMatch.searchPlaceholder')}
            aria-label={t('footprintMatch.searchPlaceholder')}
            value={search}
            onChange={e => setSearch(e.target.value)}
          />
          <button type="button" className="btn btn-sm" onClick={() => void runMatch()} disabled={loading || applying}>
            {loading ? t('footprintMatch.matching') : t('footprintMatch.rematch')}
          </button>
          <button type="button" className="btn btn-sm" data-testid="fp-match-open-rules"
            onClick={() => { if (onOpenRules) onOpenRules(); else patch({ showRules: true }) }} disabled={applying}>
            <Icon name="gear" size={13} />
            <span>{t('footprintMatch.rulesBtn')}</span>
          </button>
        </div>

        {error && <div className="fp-rules-error" role="alert">{error}</div>}

        <div className="fp-match-table-wrap">
          <div className="fp-match-head">
            <label className="fp-match-check-col">
              <input type="checkbox" checked={allSelected} onChange={toggleAll}
                disabled={selectableMatches.length === 0 || applying}
                aria-label={t('footprintMatch.selectAll')} />
            </label>
            <span>{t('app.symbols')}</span>
            <span>{t('inspector.footprint')}</span>
            <span>{t('footprintMatch.reasons')}</span>
            <span className="fp-match-score-col">{t('inspector.score')}</span>
            <span className="fp-match-preview-col" />
          </div>

          <div className="fp-match-list" data-testid="fp-match-list">
            {loading ? (
              <div className="fp-match-empty">{t('footprintMatch.matching')}</div>
            ) : visibleMatches.length === 0 ? (
              <div className="fp-match-empty">{t('footprintMatch.empty')}</div>
            ) : visibleMatches.map((item, idx) => {
              const rowKey = item.symbol_id || `${item.symbol}:${idx}`
              const disabled = Boolean(item.locked || !item.symbol_id || !item.footprint_id || item.footprint_status !== 'available')
              const checked = Boolean(item.symbol_id && selectedIds.has(item.symbol_id))
              const previewOpen = previewRowKey === rowKey && Boolean(item.footprint_id)
              return (
                <div key={rowKey} className={`fp-match-item-wrap${disabled ? ' is-disabled' : ''}`}>
                  <div className="fp-match-row" data-testid={`fp-match-row-${rowKey}`}>
                    <label className="fp-match-check-col">
                      <input type="checkbox" checked={checked} disabled={disabled || applying}
                        aria-label={item.symbol}
                        onChange={() => item.symbol_id && toggleOne(item.symbol_id)} />
                    </label>
                    <div className="fp-match-sym">
                      <span className="fp-match-sym-name" title={item.symbol}>{item.symbol}</span>
                      <span className="fp-match-sym-meta">
                        {item.pin_count ? t('duplicates.pinCount', { count: item.pin_count }) : ''}
                        {item.library_name ? ` · ${item.library_name}` : ''}
                        {item.locked ? ` · ${t('sidebar.protectedLibrary')}` : ''}
                      </span>
                    </div>
                    <div className="fp-match-fp" title={item.footprint_ref || item.footprint}>
                      <span className="is-mono">{item.footprint_ref || item.footprint}</span>
                    </div>
                    <div className="fp-match-reasons">
                      {(item.reasons || []).slice(0, 3).map(r => (
                        <span key={r} className="fp-reason-tag">{formatReasonBadge(r, t)}</span>
                      ))}
                    </div>
                    <span className="fp-match-score-col">{item.score ?? 0}%</span>
                    <div className="fp-match-preview-col">
                      {item.footprint_id && (
                        <button type="button" className="btn-ghost btn-sm"
                          aria-label={t('inspector.footprintPreview')}
                          title={t('inspector.footprintPreview')}
                          onClick={() => patch({ previewRowKey: previewOpen ? null : rowKey })}>
                          <Icon name="footprint" size={13} />
                        </button>
                      )}
                    </div>
                  </div>
                  {previewOpen && item.footprint_id && (
                    <FootprintMiniPreview footprintId={item.footprint_id} title={item.footprint_ref || item.footprint} />
                  )}
                </div>
              )
            })}
          </div>
        </div>

        <div className="modal-footer fp-match-footer">
          <span className="fp-match-summary">
            {t('footprintMatch.selectedSummary', { selected: selectedItems.length, total: visibleMatches.length })}
          </span>
          <div className="modal-footer-actions fp-match-footer-actions">
            <button type="button" className="btn" onClick={onClose} disabled={applying}>
              {t('inspector.close')}
            </button>
            <button type="button" className="btn-primary" data-testid="fp-match-apply"
              disabled={selectedItems.length === 0 || applying}
              onClick={() => patch({ showConfirm: true })}>
              {t('footprintMatch.applySelected')}
            </button>
          </div>
        </div>
      </Modal>

      {showConfirm && (
        <Modal title={t('footprintMatch.confirmTitle')} className="fp-match-confirm-modal"
          onClose={() => !applying && patch({ showConfirm: false })}>
          <div className="fp-confirm-list" data-testid="fp-match-confirm-list">
            {selectedItems.map(item => (
              <div key={item.symbol_id} className="fp-confirm-row">
                <span className="fp-confirm-sym">{item.symbol}</span>
                <span className="fp-confirm-arrow" aria-hidden="true">→</span>
                <span className="fp-confirm-fp is-mono">{item.footprint_ref || item.footprint}</span>
              </div>
            ))}
          </div>
          <div className="btn-row confirm-actions">
            <button type="button" className="btn-ghost" disabled={applying}
              onClick={() => patch({ showConfirm: false })}>
              {t('footprintMatch.back')}
            </button>
            <button type="button" className="btn-primary" data-testid="fp-match-confirm-apply"
              disabled={applying} onClick={() => void confirmApply()}>
              {applying ? t('footprintMatch.applying') : t('footprintMatch.confirmApply')}
            </button>
          </div>
        </Modal>
      )}

      {showRules && (
        <FootprintMatchingRulesModal
          onClose={() => patch({ showRules: false })}
          onSaved={() => void runMatch()}
          toastMsg={toastMsg}
        />
      )}
    </>
  )
}
