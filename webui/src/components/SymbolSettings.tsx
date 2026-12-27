import { useLayoutEffect, useRef, useState } from 'react'
import { useMutation } from '@tanstack/react-query'
import FootprintPickerSection from './inspector/FootprintPickerSection.tsx'
import ModelPickerSection from './inspector/ModelPickerSection.tsx'
import BindingConfirmDialog from './inspector/BindingConfirmDialog.tsx'
import { useTranslation } from 'react-i18next'
import { inspectorService as api } from '../services/inspector.ts'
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

import { notify } from '../stores/dialogStore.ts'

export default function SymbolSettings(props: Props) {
  if (!props.open || !props.symbol) return null
  return <SymbolSettingsBody key={JSON.stringify([props.workspaceId, props.symbol.id, props.initialSection])} {...props} />
}

function useBindingView({
  symbol, binding, bindingLoading = false, bindingError = false,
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
  const [pendingFp, setPendingFp] = useState<Candidate | null>(null)
  const [pendingModel, setPendingModel] = useState<Candidate | null>(null)
  const [confirmMode, setConfirmMode] = useState<'none' | 'apply' | 'discard'>('none')
  const showConfirm = confirmMode === 'apply'
  const showDiscard = confirmMode === 'discard'
  const setShowConfirm = (show: boolean) => setConfirmMode(show ? 'apply' : 'none')
  const setShowDiscard = (show: boolean) => setConfirmMode(show ? 'discard' : 'none')
  const session = useRef({ generation: 0, footprintId: '' })
  useLayoutEffect(() => () => { session.current.generation += 1 }, [])
  const { mutate, isPending: applying } = useMutation({ mutationFn: commit })
  const commitChanges = () => { if (!applying && changeCount && !locked) mutate(session.current.generation) }
  const locked = !!symbol?.locked
  const effectiveFootprintId = pendingFp?.id || session.current.footprintId || binding?.footprint_id || ''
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

  async function commit(ownSession: number) {
    const isCurrent = () => session.current.generation === ownSession
    if (!isCurrent()) return
    try {
      let fpId = session.current.footprintId || binding?.footprint_id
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
        session.current.footprintId = fpId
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
      onChanged?.()
      onClose()
    } catch (cause) {
      if (!isCurrent()) return
      toastMsg(t('toast.failed', { error: cause instanceof Error ? cause.message : t('toast.failedUnknown') }))
      setShowConfirm(false)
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

  return { symbol, binding, initialSection, workspaceId, onClose, statusText, locked,
    pendingFp, pendingModel, setPendingFp, setPendingModel, selectFp, selectModel,
    effectiveFootprintId, canPickModel, currentFpState, currentModelState, previewFootprintId, previewTitle,
    oldFpLabel, oldModelLabel, newFpLabel, newModelLabel, applying, changeCount, handleRequestClose,
    showConfirm, showDiscard, setShowConfirm, setShowDiscard, commitChanges }
}

export type BindingView = ReturnType<typeof useBindingView>

function SymbolSettingsBody(props: Props) {
  const { t } = useTranslation()
  const view = useBindingView(props)
  const { symbol, onClose, handleRequestClose, showDiscard, setShowDiscard, showConfirm, setShowConfirm,
    applying, locked, changeCount, setPendingFp, setPendingModel } = view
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

        <FootprintPickerSection {...view} />
        <ModelPickerSection {...view} />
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

      <BindingConfirmDialog {...view} />
    </>
  )
}
