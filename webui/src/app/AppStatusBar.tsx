import { useTranslation } from 'react-i18next'
import Icon from '../ui/Icon.tsx'
import { formatNumber } from '../lib/format.ts'

interface Props {
  resultTotal: number
  workspaceTotal: number
  selectionCount: number
  taskCount: number
  totalProblemsCount: number
  libraryStatsText: string
  libraryStatsNotice: string
  libraryTotalsText: string
  errorMessage?: string
  clearSymbolSelection(): void
  openBottomPanel(panel: 'tasks' | 'problems'): void
}

export default function AppStatusBar({ resultTotal, workspaceTotal, selectionCount, taskCount,
  totalProblemsCount, libraryStatsText, libraryStatsNotice, libraryTotalsText,
  errorMessage, clearSymbolSelection, openBottomPanel }: Props) {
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
      {/* 全库统计与上方「当前结果/已选择」分开：未知或过期时保留占位/旧值，并给出可访问说明 */}
      <span className="statusbar-library-counts" data-testid="status-library-counts" role="status"
        aria-label={`${t('sidebar.allSymbols')}: ${libraryStatsText}`}
        title={libraryStatsNotice || libraryTotalsText}>
        {libraryTotalsText}
      </span>
    </div>
  )
}
