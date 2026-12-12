import { useIssuesQuery } from '../queries/useWorkspaceQueries.ts'
import { useMemo, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { asApiError } from '../api.ts'
import Icon from '../ui/Icon.tsx'
import { formatNumber } from '../lib/format.ts'
import { taskOverview } from '../plugin-host/task-overview.ts'
import { useDialogStore } from '../stores/dialogStore.ts'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'
import { deriveBottomProblems } from './selectors.ts'

export default function AppStatusBar() {
  const { t, i18n } = useTranslation()
  const browserSnap = useSymbolBrowserStore((s) => s.browserSnap)
  const librariesError = useSymbolBrowserStore((s) => s.librariesError)
  const compTypesError = useSymbolBrowserStore((s) => s.compTypesError)
  const issues = useIssuesQuery(useSymbolBrowserStore(s => s.activeWorkspaceId))
  const clearSymbolSelection = useSymbolBrowserStore((s) => s.clearSymbolSelection)
  const runAutoMatch = useSymbolBrowserStore((s) => s.runAutoMatch)
  const checkCorrespondence = useSymbolBrowserStore((s) => s.checkCorrespondence)
  const openBottomPanel = useWorkbenchStore((s) => s.openBottomPanel)
  const setDuplicateScanOpen = useDialogStore((s) => s.setDuplicateScanOpen)
  const taskSnapshot = useSyncExternalStore(taskOverview.subscribe, taskOverview.getSnapshot, taskOverview.getSnapshot)

  const symbolsError = browserSnap.page.error ? asApiError(browserSnap.page.error) : null
  const resultTotal = browserSnap.page.total ?? 0
  const workspaceTotal = browserSnap.page.facets?.workspace_total ?? resultTotal
  const selectionCount = browserSnap.selection.ids.length
  const errorMessage = (symbolsError || (librariesError ? asApiError(librariesError) : null))?.message

  const { totalProblemsCount } = useMemo(
    () => deriveBottomProblems({ symbolsError, librariesError, compTypesError, issues, tasks: taskSnapshot.tasks }),
    [symbolsError, librariesError, compTypesError, issues, taskSnapshot.tasks],
  )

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
          <span>{t('status.tasks', { count: formatNumber(taskSnapshot.tasks.length, i18n.language) })}</span>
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
          aria-label={t('status.autoMatch')} title={t('status.autoMatch')} onClick={runAutoMatch}>
          <Icon name="footprintMatch" size={14} />
        </button>
        <button type="button" className="statusbar-button statusbar-tool" data-testid="status-duplicates"
          aria-label={t('status.duplicates')} title={t('status.duplicates')} onClick={() => setDuplicateScanOpen(true)}>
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
