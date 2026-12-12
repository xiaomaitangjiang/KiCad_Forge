import { useCallback, useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { inspectorService as api } from '../services/inspector.ts'
import { loadGraphicPreview } from '../services/graphicPreview.ts'
import type { SymbolRow } from '../models/symbol-response.ts'
import type { Binding, Candidate } from '../models/binding-response.ts'
import { Modal } from './Modals.ts'
import { footprintView, modelView } from '../lib/footprintStatus.ts'
import Icon from '../ui/Icon.tsx'

export type SettingsSection = 'footprint' | 'model'

interface Props {
  open: boolean
  symbol: SymbolRow
  binding: Binding | null
  bindingLoading?: boolean
  bindingError?: unknown
  initialSection?: SettingsSection
  workspaceId?: string
  onClose(): void
  onChanged?(): void
  toastMsg?(message: string): void
}

function FootprintInlinePreview({ footprintId, title }: { footprintId: string; title: string }) {
  const { t } = useTranslation()
  const [src, setSrc] = useState('')
  const [failed, setFailed] = useState(false)

  useEffect(() => {
    if (!footprintId) return undefined
    const controller = new AbortController()
    let objectUrl = ''
    setSrc('')
    setFailed(false)
    loadGraphicPreview(`/api/footprints/${encodeURIComponent(footprintId)}/graphics?format=svg`, controller.signal)
      .then(blob => {
        if (controller.signal.aborted) return
        objectUrl = URL.createObjectURL(blob)
        setSrc(objectUrl)
      })
      .catch(() => {
        if (!controller.signal.aborted) setFailed(true)
      })
    return () => {
      controller.abort()
      if (objectUrl) URL.revokeObjectURL(objectUrl)
    }
  }, [footprintId])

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

import { notify } from '../stores/dialogStore.ts'

export default function SymbolSettings({
  open, symbol, binding, bindingLoading = false, bindingError = false,
  initialSection = 'footprint', workspaceId = '', onClose, onChanged, toastMsg = notify,
}: Props) {
  const { t } = useTranslation()
  const bindingFailed = !!bindingError
  const bindingErrorText = !bindingError ? ''
    : (typeof bindingError === 'string' ? bindingError : (bindingError instanceof Error ? bindingError.message : typeof bindingError === 'object' && 'message' in bindingError ? String(bindingError.message) : ''))
  const statusText = (state: { failed?: boolean; labelKey: string; reasonKey: string }) => {
    if (state.failed && bindingErrorText) return t('footprintStatus.errorWithReason', { error: bindingErrorText })
    return t(state.labelKey)
  }

  const [fpQ, setFpQ] = useState('')
  const [fpLib, setFpLib] = useState('')
  const [fpLibs, setFpLibs] = useState<string[]>([])
  const [matchPins, setMatchPins] = useState(false)
  const [fpAvailableOnly, setFpAvailableOnly] = useState(true)
  const [fpWorkspaceOnly, setFpWorkspaceOnly] = useState(false)
  const [fpResults, setFpResults] = useState<Candidate[]>([])
  const [fpSearchError, setFpSearchError] = useState('')

  const [modelQ, setModelQ] = useState('')
  const [modelFormat, setModelFormat] = useState('')
  const [modelAvailableOnly, setModelAvailableOnly] = useState(true)
  const [modelWorkspaceOnly, setModelWorkspaceOnly] = useState(false)
  const [modelResults, setModelResults] = useState<Candidate[]>([])
  const [modelSearchError, setModelSearchError] = useState('')

  const [pendingFp, setPendingFp] = useState<Candidate | null>(null)
  const [pendingModel, setPendingModel] = useState<Candidate | null>(null)
  const [showConfirm, setShowConfirm] = useState(false)
  const [showDiscard, setShowDiscard] = useState(false)
  const [applying, setApplying] = useState(false)

  const latestBinding = useRef(binding)
  latestBinding.current = binding
  const latestSymbol = useRef(symbol)
  latestSymbol.current = symbol
  const latestWorkspace = useRef(workspaceId)
  latestWorkspace.current = workspaceId

  const sessionRef = useRef(0)
  const fpRequest = useRef(0)
  const modelRequest = useRef(0)
  const fpInputRef = useRef<HTMLInputElement>(null)
  const modelInputRef = useRef<HTMLInputElement>(null)

  const searchFp = useCallback(async (
    q: string,
    opts?: { library?: string; matchPins?: boolean; availableOnly?: boolean; workspaceOnly?: boolean },
  ) => {
    const request = ++fpRequest.current
    setFpQ(q)
    setFpSearchError('')
    const library = opts?.library ?? ''
    const usePins = opts?.matchPins ?? false
    const availableOnly = opts?.availableOnly ?? true
    const workspaceOnly = opts?.workspaceOnly ?? false
    const pins = latestSymbol.current?.pins
    try {
      const results = await api.searchFootprints(q, latestBinding.current?.footprint_name || '', {
        library: library || undefined,
        component_library_id: workspaceOnly && latestWorkspace.current ? latestWorkspace.current : undefined,
        pad_count: usePins && pins && pins > 0 ? pins : undefined,
        pad_tolerance: 1,
        available_only: availableOnly,
        limit: 40,
      })
      if (request === fpRequest.current) setFpResults(results || [])
    } catch (cause) {
      if (request === fpRequest.current) {
        setFpResults([])
        setFpSearchError(cause instanceof Error ? cause.message : t('toast.failedUnknown'))
      }
    }
  }, [t])

  const searchModel = useCallback(async (
    q: string,
    opts?: { format?: string; availableOnly?: boolean; workspaceOnly?: boolean },
  ) => {
    const request = ++modelRequest.current
    setModelQ(q)
    setModelSearchError('')
    const format = opts?.format ?? ''
    const availableOnly = opts?.availableOnly ?? true
    const workspaceOnly = opts?.workspaceOnly ?? false
    try {
      const results = await api.searchModels(q, latestBinding.current?.model_name || '', {
        format: format || undefined,
        component_library_id: workspaceOnly && latestWorkspace.current ? latestWorkspace.current : undefined,
        available_only: availableOnly,
        limit: 40,
      })
      if (request === modelRequest.current) setModelResults(results || [])
    } catch (cause) {
      if (request === modelRequest.current) {
        setModelResults([])
        setModelSearchError(cause instanceof Error ? cause.message : t('toast.failedUnknown'))
      }
    }
  }, [t])

  useEffect(() => {
    sessionRef.current += 1
    if (!open) return
    setFpQ(''); setFpLib(''); setMatchPins(false); setFpAvailableOnly(true); setFpWorkspaceOnly(false)
    setModelQ(''); setModelFormat(''); setModelAvailableOnly(true); setModelWorkspaceOnly(false)
    setFpResults([]); setModelResults([])
    setFpSearchError(''); setModelSearchError('')
    setPendingFp(null); setPendingModel(null)
    setShowConfirm(false); setShowDiscard(false); setApplying(false)

    const controller = new AbortController()
    void api.listFootprintLibraries('', { signal: controller.signal })
      .then(libs => { if (!controller.signal.aborted) setFpLibs(libs) })
      .catch(() => { if (!controller.signal.aborted) setFpLibs([]) })

    void searchFp('', { library: '', matchPins: false, availableOnly: true, workspaceOnly: false })
    void searchModel('', { format: '', availableOnly: true, workspaceOnly: false })

    const focusTimer = setTimeout(() => {
      if (initialSection === 'model') modelInputRef.current?.focus()
      else fpInputRef.current?.focus()
    }, 0)

    return () => {
      sessionRef.current += 1
      clearTimeout(focusTimer)
      controller.abort()
      fpRequest.current += 1
      modelRequest.current += 1
    }
  }, [open, symbol?.id, initialSection, searchFp, searchModel])

  if (!open) return null

  const locked = !!symbol?.locked
  const effectiveFootprintId = pendingFp?.id || binding?.footprint_id || ''
  const canPickModel = Boolean(effectiveFootprintId) && !locked
  const changeCount = (pendingFp ? 1 : 0) + (pendingModel ? 1 : 0)

  function selectFp(fp: Candidate) {
    if (!footprintView(fp).available || locked) return
    if (pendingFp?.id === fp.id || binding?.footprint_id === fp.id) { setPendingFp(null); return }
    setPendingFp(fp)
  }

  function selectModel(m: Candidate) {
    if (!canPickModel) return
    if (m.model_status && m.model_status !== 'available') return
    if (pendingModel?.id === m.id || binding?.model_id === m.id) { setPendingModel(null); return }
    setPendingModel(m)
  }

  function handleRequestClose() {
    if (!applying && changeCount > 0) {
      setShowDiscard(true)
      return
    }
    onClose()
  }

  async function commitChanges() {
    if (applying || changeCount === 0) return
    const ownSession = sessionRef.current
    const isCurrent = () => sessionRef.current === ownSession
    setApplying(true)
    try {
      let fpId = binding?.footprint_id
      if (pendingFp) {
        const r = await api.bindFootprint(symbol.id, pendingFp.id)
        if (!isCurrent()) return
        if (!r?.ok) {
          toastMsg(r?.error || t('toast.failedUnknown'))
          setShowConfirm(false)
          return
        }
        const fresh = await api.getBinding(symbol.id).catch(() => null)
        if (!isCurrent()) return
        fpId = fresh?.footprint_id || pendingFp.id
        setPendingFp(null)
      }
      if (pendingModel) {
        if (!fpId) {
          toastMsg(t('inspector.noFootprintFirst'))
          setShowConfirm(false)
          return
        }
        const r = await api.bindModel(fpId, pendingModel.id)
        if (!isCurrent()) return
        if (!r?.ok) {
          toastMsg(r?.error || t('toast.failedUnknown'))
          setShowConfirm(false)
          return
        }
        setPendingModel(null)
      }
      setShowConfirm(false)
      setFpQ(''); setFpResults([]); setModelQ(''); setModelResults([])
      onChanged?.()
      onClose()
    } catch (cause) {
      if (!isCurrent()) return
      toastMsg(t('toast.failed', { error: cause instanceof Error ? cause.message : t('toast.failedUnknown') }))
      setShowConfirm(false)
    } finally {
      if (isCurrent()) setApplying(false)
    }
  }

  const currentFpState = footprintView(binding || symbol, { loading: bindingLoading, failed: bindingFailed })
  const currentModelState = modelView(binding || symbol, { loading: bindingLoading, failed: bindingFailed })
  const previewFootprintId = pendingFp?.id || (currentFpState.available ? (binding?.footprint_id || '') : '')
  const previewTitle = pendingFp
    ? (pendingFp.library ? `${pendingFp.library}:${pendingFp.name}` : (pendingFp.name || ''))
    : (binding?.footprint_name || currentFpState.reference || t('inspector.footprintPreview'))

  const oldFpLabel = binding?.footprint_name || currentFpState.reference || t('inspector.notAssigned')
  const newFpLabel = pendingFp ? (pendingFp.library ? `${pendingFp.library}:${pendingFp.name}` : (pendingFp.name || pendingFp.id)) : ''
  const oldModelLabel = binding?.model_name || t('inspector.notAssigned')
  const newModelLabel = pendingModel ? (pendingModel.name || pendingModel.id) : ''

  return (
    <>
      <Modal
        title={`${symbol.name} — ${t('inspector.settings')}`}
        className="symbol-settings-modal"
        onClose={handleRequestClose}
        onEscape={() => {
          if (showDiscard) setShowDiscard(false)
          else if (showConfirm) { if (!applying) setShowConfirm(false) }
          else handleRequestClose()
        }}
      >
        {locked && (
          <div className="inspector-locked inspector-locked-inline" role="note">
            <Icon name="lock" size={13} className="inspector-locked-icon" />
            <span>{t('inspector.lockedHint')}</span>
          </div>
        )}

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
              ref={fpInputRef}
              className="kf-input modal-search"
              value={fpQ}
              onChange={e => void searchFp(e.target.value, {
                library: fpLib, matchPins, availableOnly: fpAvailableOnly, workspaceOnly: fpWorkspaceOnly,
              })}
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
                setFpLib(nextLib)
                void searchFp(fpQ, {
                  library: nextLib, matchPins, availableOnly: fpAvailableOnly, workspaceOnly: fpWorkspaceOnly,
                })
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
                    setMatchPins(next)
                    void searchFp(fpQ, {
                      library: fpLib, matchPins: next, availableOnly: fpAvailableOnly, workspaceOnly: fpWorkspaceOnly,
                    })
                  }} />
                <span>{t('symbolSettings.matchPins')}</span>
              </label>
            ) : null}
            <label className="settings-filter-check">
              <input type="checkbox" checked={fpAvailableOnly} disabled={locked}
                onChange={e => {
                  const next = e.target.checked
                  setFpAvailableOnly(next)
                  void searchFp(fpQ, {
                    library: fpLib, matchPins, availableOnly: next, workspaceOnly: fpWorkspaceOnly,
                  })
                }} />
              <span>{t('symbolSettings.availableOnly')}</span>
            </label>
            {workspaceId ? (
              <label className="settings-filter-check">
                <input type="checkbox" checked={fpWorkspaceOnly} disabled={locked}
                  onChange={e => {
                    const next = e.target.checked
                    setFpWorkspaceOnly(next)
                    void searchFp(fpQ, {
                      library: fpLib, matchPins, availableOnly: fpAvailableOnly, workspaceOnly: next,
                    })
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
              ref={modelInputRef}
              className="kf-input modal-search"
              value={modelQ}
              onChange={e => void searchModel(e.target.value, {
                format: modelFormat, availableOnly: modelAvailableOnly, workspaceOnly: modelWorkspaceOnly,
              })}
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
                setModelFormat(next)
                void searchModel(modelQ, {
                  format: next, availableOnly: modelAvailableOnly, workspaceOnly: modelWorkspaceOnly,
                })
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
                  setModelAvailableOnly(next)
                  void searchModel(modelQ, {
                    format: modelFormat, availableOnly: next, workspaceOnly: modelWorkspaceOnly,
                  })
                }} />
              <span>{t('symbolSettings.availableOnly')}</span>
            </label>
            {workspaceId ? (
              <label className="settings-filter-check">
                <input type="checkbox" checked={modelWorkspaceOnly} disabled={!canPickModel}
                  data-testid="settings-model-workspace-only"
                  onChange={e => {
                    const next = e.target.checked
                    setModelWorkspaceOnly(next)
                    void searchModel(modelQ, {
                      format: modelFormat, availableOnly: modelAvailableOnly, workspaceOnly: next,
                    })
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

        <div className="settings-footer">
          <span className="settings-footer-status" data-testid="settings-staged-status">
            {changeCount > 0
              ? t('symbolSettings.pendingCount', { count: changeCount })
              : t('symbolSettings.unchanged')}
          </span>
          <div className="modal-actions modal-footer-actions">
            {changeCount > 0 ? (
              <>
                <button type="button" className="btn" onClick={() => { setPendingFp(null); setPendingModel(null) }}>
                  {t('symbolSettings.clearSelection')}
                </button>
                <button type="button" className="btn-primary" data-testid="settings-apply-btn"
                  onClick={() => setShowConfirm(true)}>
                  {t('inspector.confirmApply')}
                </button>
              </>
            ) : (
              <button type="button" className="btn" onClick={onClose}>{t('inspector.close')}</button>
            )}
          </div>
        </div>
      </Modal>

      {showConfirm && (
        <Modal
          title={t('symbolSettings.confirmTitle')}
          className="settings-confirm-modal"
          onClose={() => !applying && setShowConfirm(false)}
        >
          <div className="settings-diff-list" data-testid="settings-confirm-diff">
            {pendingFp && (
              <div className="settings-diff-row">
                <span className="settings-diff-label">{t('inspector.bindFootprint')}</span>
                <span className="settings-diff-old is-mono" title={oldFpLabel}>{oldFpLabel}</span>
                <span className="settings-diff-arrow" aria-hidden="true">→</span>
                <span className="settings-diff-new is-mono" title={newFpLabel}>{newFpLabel}</span>
              </div>
            )}
            {pendingModel && (
              <div className="settings-diff-row">
                <span className="settings-diff-label">{t('inspector.bindModel')}</span>
                <span className="settings-diff-old is-mono" title={oldModelLabel}>{oldModelLabel}</span>
                <span className="settings-diff-arrow" aria-hidden="true">→</span>
                <span className="settings-diff-new is-mono" title={newModelLabel}>{newModelLabel}</span>
              </div>
            )}
          </div>
          <div className="btn-row confirm-actions">
            <button type="button" className="btn-ghost" disabled={applying}
              onClick={() => setShowConfirm(false)}>
              {t('footprintMatch.back')}
            </button>
            <button type="button" className="btn-primary" data-testid="settings-confirm-apply"
              disabled={applying} onClick={() => void commitChanges()}>
              {applying ? t('footprintMatch.applying') : t('footprintMatch.confirmApply')}
            </button>
          </div>
        </Modal>
      )}

      {showDiscard && (
        <Modal
          title={t('symbolSettings.discardTitle')}
          className="confirm-modal"
          onClose={() => setShowDiscard(false)}
        >
          <p className="confirm-message">{t('symbolSettings.discardMessage')}</p>
          <div className="btn-row confirm-actions">
            <button type="button" className="btn-ghost" onClick={() => setShowDiscard(false)}>
              {t('symbolSettings.keepEditing')}
            </button>
            <button type="button" className="btn-primary" data-testid="settings-discard-confirm"
              onClick={() => { setShowDiscard(false); onClose() }}>
              {t('symbolSettings.discardConfirm')}
            </button>
          </div>
        </Modal>
      )}
    </>
  )
}
