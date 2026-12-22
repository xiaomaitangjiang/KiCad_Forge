import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../../api.ts'
import { Modal } from '../Dialog.tsx'

export default function UpdateAvailableModal({ opener, version, releaseUrl, onClose, onEscape }: {
  opener: HTMLElement | null
  version: string
  releaseUrl: string
  onClose(): void
  onEscape(): void
}) {
  const { t } = useTranslation()
  const [releaseError, setReleaseError] = useState<string | null>(null)

  async function openRelease() {
    setReleaseError(null)
    try {
      const result = await api.openUrl(releaseUrl)
      if (!result?.ok) throw new Error(result?.error || '')
      onClose()
    } catch (cause) {
      const error = asApiError(cause)
      setReleaseError(error.message || '')
    }
  }

  return (
    <Modal
      finalFocus={() => opener?.isConnected ? opener : true}
      title={t('topbar.updateAvailable', { version })}
      className="update-modal"
      onClose={onClose}
      onEscape={onEscape}
    >
      {releaseError !== null ? (
        <p className="update-error" role="alert">
          {t('topbar.openReleaseFailed', { error: releaseError || t('topbar.failedUnknown') })}
        </p>
      ) : null}
      <div className="about-actions update-actions">
        <button type="button" className="btn-ghost" onClick={onClose}>{t('topbar.close')}</button>
        <button type="button" className="btn-primary" data-autofocus onClick={openRelease}>{t('topbar.viewRelease')}</button>
      </div>
    </Modal>
  )
}
