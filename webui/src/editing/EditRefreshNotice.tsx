import { useTranslation } from 'react-i18next'
import type { createEditRefreshCoordinator } from '../lib/editRefresh.ts'

interface Props {
  editRefresh: ReturnType<ReturnType<typeof createEditRefreshCoordinator>['getSnapshot']>
  retryEditRefresh(): void
  dismissEditRefresh(): void
}

export default function EditRefreshNotice({ editRefresh, retryEditRefresh, dismissEditRefresh }: Props) {
  const { t } = useTranslation()
  if (!editRefresh) return null
  return (
    <div
      className={`edit-refresh-notice ${editRefresh.status}`}
      data-testid="edit-refresh-notice"
      role={editRefresh.status === 'failed' ? 'alert' : 'status'}
      aria-live={editRefresh.status === 'failed' ? 'assertive' : 'polite'}>
      <span className="edit-refresh-message">
        {editRefresh.status === 'refreshing' && t('topbar.commitRefreshing')}
        {editRefresh.status === 'superseded' && t('topbar.commitRefreshSuperseded')}
        {editRefresh.status === 'failed' && ((editRefresh.missingCount ?? 0) > 0
          ? editRefresh.error
          : t('topbar.commitRefreshFailed', { error: editRefresh.error || t('toast.failedUnknown') }))}
      </span>
      {editRefresh.status !== 'refreshing' && (
        <span className="edit-refresh-actions">
          <button type="button" className="statusbar-button"
            onClick={retryEditRefresh}>{t('topbar.commitRefreshRetry')}</button>
          <button type="button" className="statusbar-button"
            onClick={dismissEditRefresh}>{t('topbar.dismiss')}</button>
        </span>
      )}
    </div>
  )
}
