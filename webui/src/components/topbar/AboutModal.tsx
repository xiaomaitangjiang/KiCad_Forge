import { useTranslation } from 'react-i18next';
import type { AppInfo } from '../../models/workspace.ts';
import { Modal } from '../Dialog.tsx';

export default function AboutModal({ opener, appInfo, onClose, onEscape, openHomepage }: { opener: HTMLElement | null; appInfo: AppInfo | null; onClose(): void; onEscape(): void; openHomepage(): void }) {
  const { t } = useTranslation()
  return (
    <Modal finalFocus={() => opener?.isConnected ? opener : true} title={t('topbar.aboutApp')} className="about-modal" onClose={onClose} onEscape={onEscape}>
      <img className="about-logo" src="/kiforge-wordmark.png" alt="KiCad Forge" />
      <p className="about-version">{t('topbar.version', { version: appInfo?.version || '—' })}</p>
      <p className="about-text">{t('topbar.aboutText')}</p>
      <p className="about-text">{t('topbar.license')}</p>
      <p className="about-text about-notice">{t('topbar.renameNotice')}</p>
      {appInfo?.log_dir ? <p className="about-path">{appInfo.log_dir}</p> : null}
      <div className="about-actions">
        <button type="button" className="btn-ghost" onClick={openHomepage}>{t('topbar.homepage')}</button>
        <button type="button" className="btn-primary" onClick={onClose}>{t('topbar.close')}</button>
      </div>
    </Modal>
  )
}
