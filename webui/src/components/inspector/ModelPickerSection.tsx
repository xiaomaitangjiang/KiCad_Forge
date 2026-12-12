import { useReducer } from 'react'
import { useQuery } from '@tanstack/react-query'
import { useTranslation } from 'react-i18next'
import { queryKeys } from '../../queries/queryKeys.ts'
import { inspectorService as api } from '../../services/inspector.ts'
import type { BindingView } from '../SymbolSettings.tsx'
import { modelView } from '../../lib/footprintStatus.ts'

const initial = { modelQ: "", modelFormat: "", modelAvailableOnly: true, modelWorkspaceOnly: false }

export default function ModelPickerSection({
  currentModelState, oldModelLabel, pendingModel, selectModel, effectiveFootprintId, canPickModel, initialSection, locked, statusText, binding, symbol, workspaceId,
}: BindingView) {
  const { t } = useTranslation()
  // A late binding read changes the ranking hint for the next user search only.
  const defaults = { ...initial, near: binding?.model_name || '' }
  const [filters, update] = useReducer((prev: typeof defaults, next: Partial<typeof defaults>) => ({ ...prev, ...next }), defaults)
  const patch = (change: Partial<typeof initial>) => update({ ...change, near: defaults.near })
  const { modelQ, modelFormat, modelAvailableOnly, modelWorkspaceOnly } = filters
  const { near } = filters
  const search = useQuery({
    queryKey: queryKeys.modelSearch({ workspaceId, symbol: symbol.id, ...filters }),
    queryFn: ({ signal }) => api.searchModels(modelQ, near, {
      signal, available_only: modelAvailableOnly, limit: 40,
      component_library_id: modelWorkspaceOnly && workspaceId ? workspaceId : undefined,
      format: modelFormat || undefined,
    }),
  })
  const modelResults = search.data ?? []
  const modelSearchError = search.error?.message
  return (
    <div className={`modal-section${initialSection === 'model' ? ' is-focused-section' : ''}`}>
      <label>{t('inspector.bindModel')}</label>
      <div className="modal-current" data-testid="settings-current-model" data-status={currentModelState.status}>
        {oldModelLabel}
        {currentModelState.usable ? null : (
          <span className={`status-note ${currentModelState.tone}`}> · {statusText(currentModelState)}</span>
        )}
      </div>

      {!effectiveFootprintId && !locked && (
        <div className="settings-inline-hint" data-testid="settings-model-need-fp" role="note">
          {t('inspector.noFootprintFirst')}
        </div>
      )}

      <div className="settings-filter-bar" data-testid="settings-model-filters">
        <input
          data-autofocus={initialSection === 'model' ? "" : undefined}
          className="kf-input modal-search"
          value={modelQ}
          onChange={e => patch({ modelQ: e.target.value })}
          placeholder={t('inspector.searchModel')}
          disabled={!canPickModel}
        />
        <select
          className="kf-select settings-filter-select"
          aria-label={t('symbolSettings.allFormats')}
          value={modelFormat}
          disabled={!canPickModel}
          onChange={e => {
            const next = e.target.value
            patch({ modelFormat: next })
          }}
        >
          <option value="">{t('symbolSettings.allFormats')}</option>
          <option value="step">STEP</option>
          <option value="wrl">WRL</option>
        </select>
        <label className="settings-filter-check">
          <input type="checkbox" checked={modelAvailableOnly} disabled={!canPickModel}
            onChange={e => {
              const next = e.target.checked
              patch({ modelAvailableOnly: next })
            }} />
          <span>{t('symbolSettings.availableOnly')}</span>
        </label>
        {workspaceId ? (
          <label className="settings-filter-check">
            <input type="checkbox" checked={modelWorkspaceOnly} disabled={!canPickModel}
              data-testid="settings-model-workspace-only"
              onChange={e => {
                const next = e.target.checked
                patch({ modelWorkspaceOnly: next })
              }} />
            <span>{t('symbolSettings.currentWorkspaceOnly')}</span>
          </label>
        ) : null}
      </div>

      <div className="modal-results">
        {modelSearchError && (
          <div className="search-popover-error" data-testid="settings-model-search-error" role="alert">
            {modelSearchError}
          </div>
        )}
        {modelResults.map(m => {
          const unavailable = Boolean(m.model_status && m.model_status !== 'available')
          const state = modelView({
            footprint_status: 'available',
            model_status: m.model_status || 'available',
            model_reason: m.model_reason,
          })
          const selectable = canPickModel && !unavailable
          const isStaged = pendingModel?.id === m.id
          const isCurrent = !pendingModel && binding?.model_id === m.id
          return (
            <div
              key={m.id}
              className={`search-popover-item${selectable ? '' : ' disabled'}${isStaged ? ' is-selected' : ''}`}
              data-testid={`settings-model-${m.id}`}
              data-status={m.model_status || 'available'}
              data-selectable={selectable ? 'true' : 'false'}
              aria-selected={isStaged || isCurrent}
              onClick={() => selectable && selectModel(m)}
            >
              <span className="search-popover-name">{m.name}</span>
              <span className="settings-row-trailing">
                {isStaged && <span className="settings-selected-badge">{t('symbolSettings.selected')}</span>}
                {m.format != null && <span className="search-popover-extra">{m.format}</span>}
                {unavailable && (
                  <span className={`status-note ${state.tone}`}>{t(state.labelKey)}</span>
                )}
              </span>
            </div>
          )
        })}
      </div>
    </div>
  )
}
