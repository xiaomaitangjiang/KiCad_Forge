import { useTranslation } from 'react-i18next'
import { Modal } from '../Modals.ts'
import type { BindingView } from '../SymbolSettings.tsx'

export default function BindingConfirmDialog({
  applying, pendingFp, pendingModel, showConfirm, showDiscard, setShowConfirm, setShowDiscard,
  oldFpLabel, oldModelLabel, newFpLabel, newModelLabel, commitChanges, onClose,
}: BindingView) {
  const { t } = useTranslation()
  return <>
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
}
