import { useReducer } from 'react'
import { useQuery } from '@tanstack/react-query'
import { useTranslation } from 'react-i18next'
import { queryKeys } from '../../queries/queryKeys.ts'
import { inspectorService as api } from '../../services/inspector.ts'
import type { BindingView } from '../SymbolSettings.tsx'
import { footprintView } from '../../lib/footprintStatus.ts'
import { useGraphicPreviewQuery } from '../../queries/useGraphicPreviewQuery.ts'
function FootprintInlinePreview({ footprintId, title }: { footprintId: string; title: string }) {
  const { t } = useTranslation()
  const previewUrl = footprintId
    ? `/api/footprints/${encodeURIComponent(footprintId)}/graphics?format=svg`
    : null
  const { url: src, error } = useGraphicPreviewQuery(previewUrl)
  const failed = error !== null

  if (!footprintId) {
    return (
      <div className="settings-fp-preview is-empty" data-testid="settings-fp-preview">
        <span>{t('symbolSettings.previewPlaceholder')}</span>
      </div>
    )
  }

  return (
    <div className="settings-fp-preview" data-testid="settings-fp-preview">
      <div className="settings-fp-preview-title">{title}</div>
      {failed ? (
        <span className="settings-fp-preview-muted">{t('inspector.footprintPreviewError')}</span>
      ) : src ? (
        <img src={src} alt={title} />
      ) : (
        <span className="settings-fp-preview-muted">{t('footprintMatch.loading')}</span>
      )}
    </div>
  )
}

const initial = { fpQ: "", fpLib: "", matchPins: false, fpAvailableOnly: true, fpWorkspaceOnly: false }

export default function FootprintPickerSection({
  currentFpState, oldFpLabel, pendingFp, selectFp, previewFootprintId, previewTitle, initialSection, locked, statusText, binding, symbol, workspaceId,
}: BindingView) {
  const { t } = useTranslation()
  // A late binding read changes the ranking hint for the next user search only.
  const defaults = { ...initial, near: binding?.footprint_name || '' }
  const [filters, update] = useReducer((prev: typeof defaults, next: Partial<typeof defaults>) => ({ ...prev, ...next }), defaults)
  const patch = (change: Partial<typeof initial>) => update({ ...change, near: defaults.near })
  const { fpQ, fpLib, matchPins, fpAvailableOnly, fpWorkspaceOnly } = filters
  const { data: fpLibs = [] } = useQuery({
    queryKey: queryKeys.footprintLibraries(workspaceId),
    queryFn: ({ signal }) => api.listFootprintLibraries('', { signal }),
  })
  const { near } = filters
  const search = useQuery({
    queryKey: queryKeys.footprintSearch({ workspaceId, symbol: symbol.id, ...filters, pins: symbol.pins }),
    queryFn: ({ signal }) => api.searchFootprints(fpQ, near, {
      signal, available_only: fpAvailableOnly, limit: 40,
      component_library_id: fpWorkspaceOnly && workspaceId ? workspaceId : undefined,
      library: fpLib || undefined, pad_tolerance: 1,
      pad_count: matchPins && symbol.pins && symbol.pins > 0 ? symbol.pins : undefined,
    }),
  })
  const fpResults = search.data ?? []
  const fpSearchError = search.error?.message
  return (
    <div className={`modal-section${initialSection === 'footprint' ? ' is-focused-section' : ''}`}>
      <label>{t('inspector.bindFootprint')}</label>
      <div className="modal-current" data-testid="settings-current-footprint" data-status={currentFpState.status}>
        {oldFpLabel}
        {currentFpState.available ? null : (
          <span className={`status-note ${currentFpState.tone}`}> · {statusText(currentFpState)}</span>
        )}
      </div>

      <div className="settings-filter-bar" data-testid="settings-fp-filters">
        <input
          data-autofocus={initialSection === 'footprint' ? "" : undefined}
          className="kf-input modal-search"
          value={fpQ}
          onChange={e => patch({ fpQ: e.target.value })}
          placeholder={t('inspector.searchFootprint')}
          disabled={locked}
        />
        <select
          className="kf-select settings-filter-select"
          aria-label={t('symbolSettings.allLibraries')}
          value={fpLib}
          disabled={locked}
          onChange={e => {
            const nextLib = e.target.value
            patch({ fpLib: nextLib })
          }}
        >
          <option value="">{t('symbolSettings.allLibraries')}</option>
          {fpLibs.map(lib => <option key={lib} value={lib}>{lib}</option>)}
        </select>
        {symbol.pins && symbol.pins > 0 ? (
          <label className="settings-filter-check">
            <input type="checkbox" checked={matchPins} disabled={locked}
              onChange={e => {
                const next = e.target.checked
                patch({ matchPins: next })
              }} />
            <span>{t('symbolSettings.matchPins')}</span>
          </label>
        ) : null}
        <label className="settings-filter-check">
          <input type="checkbox" checked={fpAvailableOnly} disabled={locked}
            onChange={e => {
              const next = e.target.checked
              patch({ fpAvailableOnly: next })
            }} />
          <span>{t('symbolSettings.availableOnly')}</span>
        </label>
        {workspaceId ? (
          <label className="settings-filter-check">
            <input type="checkbox" checked={fpWorkspaceOnly} disabled={locked}
              onChange={e => {
                const next = e.target.checked
                patch({ fpWorkspaceOnly: next })
              }} />
            <span>{t('symbolSettings.currentWorkspaceOnly')}</span>
          </label>
        ) : null}
      </div>

      <div className="settings-fp-split">
        <div className="modal-results">
          {fpSearchError && (
            <div className="search-popover-error" data-testid="settings-fp-search-error" role="alert">
              {fpSearchError}
            </div>
          )}
          {fpResults.map(fp => {
            const state = footprintView(fp)
            const selectable = state.available && !locked
            const isStaged = pendingFp?.id === fp.id
            const isCurrent = !pendingFp && binding?.footprint_id === fp.id
            return (
              <div
                key={fp.id}
                className={`search-popover-item${selectable ? '' : ' disabled'}${isStaged ? ' is-selected' : ''}`}
                data-testid={`settings-fp-${fp.id}`}
                data-status={state.status}
                data-selectable={selectable ? 'true' : 'false'}
                aria-selected={isStaged || isCurrent}
                onClick={() => selectable && selectFp(fp)}
              >
                <span className="search-popover-name">
                  {fp.library ? `${fp.library}:${fp.name}` : fp.name}
                </span>
                <span className="settings-row-trailing">
                  {isStaged && <span className="settings-selected-badge">{t('symbolSettings.selected')}</span>}
                  {fp.pad_count != null && <span className="search-popover-extra">{fp.pad_count}p</span>}
                  {!state.available && (
                    <span className={`status-note ${state.tone}`}>{t(state.labelKey)}</span>
                  )}
                </span>
              </div>
            )
          })}
        </div>
        <FootprintInlinePreview footprintId={previewFootprintId} title={previewTitle} />
      </div>
    </div>
  )
}
