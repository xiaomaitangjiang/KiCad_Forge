import { useTranslation } from 'react-i18next'
import Icon from '../ui/Icon.tsx'
import { formatNumber } from '../lib/format.ts'

interface Props {
  resultTotal: number
  workspaceTotal: number
  selectionCount: number
  taskCount: number
  totalProblemsCount: number
  errorMessage?: string
  autoMatch(): void
  showDuplicates(): void
  checkCorrespondence(): void
  clearSymbolSelection(): void
  openBottomPanel(panel: 'tasks' | 'problems'): void
}

export default function AppStatusBar({ resultTotal, workspaceTotal, selectionCount, taskCount,
  totalProblemsCount, errorMessage, clearSymbolSelection, openBottomPanel,
  autoMatch, showDuplicates, checkCorrespondence }: Props) {
  const { t, i18n } = useTranslation()
  return (
    <div className="statusbar">
      <span className="statusbar-results" data-testid="status-results">
        {resultTotal !== workspaceTotal
          ? t('status.resultOfWorkspace', {
              count: formatNumber(resultTotal, i18n.language),
              total: formatNumber(workspaceTotal, i18n.language),
            })
          : t('status.result', { count: formatNumber(resultTotal, i18n.language) })}
      </span>
      {selectionCount > 0 && (
        <span className="statusbar-selection" data-testid="status-selection">
          <span className="statusbar-dot" aria-hidden="true">·</span>
          <span>{t('status.selectedShort', { count: formatNumber(selectionCount, i18n.language) })}</span>
          <button type="button" className="statusbar-button statusbar-link"
            onClick={clearSymbolSelection}>{t('app.clearSelection')}</button>
        </span>
      )}
      {/* 加载失败要显示出来：空列表和「请求挂了」不是一回事 */}
      {errorMessage !== undefined && (
        <span className="statusbar-error">
          {t('status.loadFailed', { error: errorMessage })}
        </span>
      )}
      <span className="statusbar-divider" aria-hidden="true" />
      <span className="statusbar-item-group">
        <button type="button" className="statusbar-button" data-testid="status-tasks"
          onClick={() => openBottomPanel('tasks')}
          title={t('workbench.tasks')}>
          <Icon name="tasks" size={12} />
          <span>{t('status.tasks', { count: formatNumber(taskCount, i18n.language) })}</span>
        </button>
        <button type="button" className="statusbar-button" data-testid="status-problems"
          onClick={() => openBottomPanel('problems')}
          title={t('workbench.problems')}>
          <Icon name="issue" size={12} />
          <span>{t('status.problems', { count: formatNumber(totalProblemsCount, i18n.language) })}</span>
        </button>
      </span>
      <span className="statusbar-tools" role="group" aria-label={t('status.tools')}>
        <button type="button" className="statusbar-button statusbar-tool" data-testid="status-automatch"
          aria-label={t('status.autoMatch')} title={t('status.autoMatch')} onClick={autoMatch}>
          <Icon name="footprintMatch" size={14} />
        </button>
        <button type="button" className="statusbar-button statusbar-tool" data-testid="status-duplicates"
          aria-label={t('status.duplicates')} title={t('status.duplicates')} onClick={showDuplicates}>
          <Icon name="layers" size={14} />
        </button>
        <button type="button" className="statusbar-button statusbar-tool" data-testid="status-check"
          aria-label={t('status.check')} title={t('status.check')} onClick={checkCorrespondence}>
          <Icon name="shieldCheck" size={14} />
        </button>
      </span>
    </div>
  )
}
