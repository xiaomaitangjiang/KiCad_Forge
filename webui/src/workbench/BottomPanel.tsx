import type { TaskSnapshot } from '@kiforge/plugin-sdk'
type Task = Pick<TaskSnapshot, 'id' | 'action' | 'state' | 'phase' | 'error' | 'uncertain'> & {pluginId: string; updatedAt?: number}
export interface BottomProblem {
  id?: string
  source?: string
  severity?: string
  message: string
  symbolId?: string
  libraryId?: string
  libraryName?: string
  componentLibraryId?: string
  issueType?: string
}
interface Props {
  activeViewId?: string
  onChange?(id: string): void
  onClose?(): void
  tasks?: readonly Task[]
  problems?: BottomProblem[]
  totalProblems?: number | null
  onSelectProblem?(problem: BottomProblem): void
  onRecheckProblems?(): void
  onFilterProblemsInList?(issueType?: string): void
}
import { useEffect, useMemo, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { formatTaskDiagnosticTime, formatTaskDiagnostics } from '../lib/task-diagnostics.ts'
import { formatNumber } from '../lib/format.ts'
import Icon from '../ui/Icon.tsx'
import { Tabs } from '../ui/Tabs.tsx'

const VIEWS = [
  { id: 'tasks', labelKey: 'workbench.tasks' },
  { id: 'problems', labelKey: 'workbench.problems' },
] as const
const ERROR_PREVIEW_CHARS = 120

const ISSUE_TYPE_LABEL_KEYS: Record<string, string> = {
  footprint_unassigned: 'issueType.footprint_unassigned',
  footprint_not_found: 'issueType.footprint_not_found',
  footprint_ambiguous: 'issueType.footprint_ambiguous',
  footprint_stale: 'issueType.footprint_stale',
  footprint_check_failed: 'issueType.footprint_check_failed',
  model_unassigned: 'issueType.model_unassigned',
  model_stale: 'issueType.model_stale',
  model_check_failed: 'issueType.model_check_failed',
}

function resolveViewId(value: string) {
  // 旧配置里的 output 在 layout 层已迁移；这里再做一次防御，避免中心面板闪现已删除视图。
  return value === 'problems' ? 'problems' : 'tasks'
}

/** Read-only task/problems panel. Tasks are observed, never owned. */
export default function BottomPanel({
  activeViewId = 'tasks', onChange, onClose, tasks = [], problems = [], totalProblems = null,
  onSelectProblem, onRecheckProblems, onFilterProblemsInList,
}: Props) {
  const { t, i18n } = useTranslation()
  const [expandedErrors, setExpandedErrors] = useState(() => new Set<string>())
  const [copyState, setCopyState] = useState<{id: string; ok: boolean} | null>(null)
  const [problemFilter, setProblemFilter] = useState('')
  const copyTimerRef = useRef<ReturnType<typeof setTimeout> | undefined>(undefined)
  const viewId = resolveViewId(activeViewId)
  const problemTotal = totalProblems !== null && Number.isInteger(totalProblems) && totalProblems >= problems.length
    ? totalProblems
    : problems.length
  const counts = { tasks: tasks.length, problems: problemTotal }
  const truncatedProblems = problemTotal > problems.length

  const issueTypeCounts = useMemo(() => {
    const map = new Map<string, number>()
    for (const p of problems) {
      if (!p.issueType) continue
      map.set(p.issueType, (map.get(p.issueType) || 0) + 1)
    }
    return Array.from(map.entries())
  }, [problems])

  const activeProblemFilter = problemFilter && issueTypeCounts.some(([code]) => code === problemFilter)
    ? problemFilter
    : ''
  const visibleProblems = useMemo(() => (
    activeProblemFilter
      ? problems.filter(p => p.issueType === activeProblemFilter)
      : problems
  ), [problems, activeProblemFilter])

  useEffect(() => () => {
    if (copyTimerRef.current) clearTimeout(copyTimerRef.current)
  }, [])

  function toggleError(taskId: string) {
    setExpandedErrors(previous => {
      const next = new Set(previous)
      if (next.has(taskId)) next.delete(taskId)
      else next.add(taskId)
      return next
    })
  }

  async function copyDiagnostics(task: Task) {
    if (copyTimerRef.current) clearTimeout(copyTimerRef.current)
    try {
      if (typeof navigator === 'undefined' || !navigator.clipboard?.writeText) {
        throw new Error('clipboard unavailable')
      }
      await navigator.clipboard.writeText(formatTaskDiagnostics(task))
      setCopyState({ id: task.id, ok: true })
    } catch {
      setCopyState({ id: task.id, ok: false })
    }
    copyTimerRef.current = setTimeout(() => setCopyState(null), 2600)
  }

  return (
    <section className="bottom-panel" aria-label={t('workbench.bottomPanel')}>
      <div className="bottom-panel-header">
        <Tabs.Root
          value={viewId}
          onValueChange={(value) => { if (typeof value === 'string') onChange?.(value) }}
          render={<Tabs.List className="bottom-panel-tabs" />}
        >
          {VIEWS.map((view) => (
            <Tabs.Tab
              key={view.id}
              value={view.id}
              data-view={view.id}
              className={`bottom-panel-tab${viewId === view.id ? ' selected' : ''}`}
            >
              {t(view.labelKey)}
              {counts[view.id] > 0 && (
                <span className="bottom-panel-count">{formatNumber(counts[view.id], i18n.language)}</span>
              )}
            </Tabs.Tab>
          ))}
        </Tabs.Root>
        <button type="button" className="bottom-panel-close" aria-label={t('workbench.closePanel')} title={t('workbench.closePanel')} onClick={onClose}>
          <Icon name="close" size={13} />
        </button>
      </div>
      <div className="bottom-panel-body bottom-panel-body-list">
        {viewId === 'tasks' && (tasks.length ? (
          <ul className="bottom-panel-list" data-testid="bottom-task-list">
            {tasks.map((task, index) => {
              const error = task.error ? String(task.error) : ''
              const expanded = expandedErrors.has(task.id)
              const timestamp = formatTaskDiagnosticTime(task.updatedAt)
              const errorId = `bottom-task-error-${index}`
              const feedback = copyState?.id === task.id ? copyState : null
              return (
                <li key={task.id} className="bottom-panel-task" data-state={task.state} data-task-id={task.id}>
                  <span className={`bottom-panel-task-state state-${task.state}`}>{task.state}</span>
                  {task.uncertain === true && (
                    <span
                      className="bottom-panel-task-uncertain"
                      data-uncertain="true"
                      role="note"
                      title={t('workbench.taskUncertainHint')}
                      aria-label={t('workbench.taskUncertainHint')}
                    >
                      {t('workbench.taskUncertain')}
                    </span>
                  )}
                  <span className="bottom-panel-task-action" title={task.id}>{task.action}</span>
                  <span className="bottom-panel-task-plugin">{task.pluginId}</span>
                  {task.phase && <span className="bottom-panel-task-phase">{task.phase}</span>}
                  {timestamp && (
                    <time className="bottom-panel-task-time" dateTime={timestamp} title={timestamp}>{timestamp}</time>
                  )}
                  {error && (
                    <span className="bottom-panel-task-error-wrap">
                      <span id={errorId} className={`bottom-panel-task-error${expanded ? ' expanded' : ''}`} title={error}>{error}</span>
                      {error.length > ERROR_PREVIEW_CHARS && (
                        <button
                          type="button"
                          className="bottom-panel-error-toggle"
                          aria-expanded={expanded}
                          aria-controls={errorId}
                          onClick={() => toggleError(task.id)}
                        >
                          {expanded ? t('workbench.hideError') : t('workbench.showError')}
                        </button>
                      )}
                    </span>
                  )}
                  <button
                    type="button"
                    className="bottom-panel-task-copy"
                    aria-label={`${t('workbench.copyDiagnostics')}: ${task.action || task.id}`}
                    title={`${t('workbench.copyDiagnostics')}: ${task.action || task.id}`}
                    onClick={() => copyDiagnostics(task)}
                  >
                    {t('workbench.copyDiagnostics')}
                  </button>
                  {feedback && (
                    <span className={`bottom-panel-copy-feedback${feedback.ok ? '' : ' is-error'}`} role="status" aria-live="polite">
                      {feedback.ok ? t('workbench.diagnosticsCopied') : t('workbench.diagnosticsCopyFailed')}
                    </span>
                  )}
                </li>
              )
            })}
          </ul>
        ) : <span className="bottom-panel-empty">{t('workbench.noTasks')}</span>)}
        {viewId === 'problems' && (
          <div className="bottom-panel-problems-wrap">
            {(onRecheckProblems || onFilterProblemsInList || issueTypeCounts.length > 0) && (
              <div className="bottom-panel-problems-toolbar" data-testid="bottom-problems-toolbar">
                {issueTypeCounts.length > 0 && (
                  <div className="bottom-panel-problem-filters" role="group" aria-label={t('workbench.problemFilters')}>
                    <button
                      type="button"
                      className={`bottom-panel-filter-chip${!activeProblemFilter ? ' active' : ''}`}
                      onClick={() => setProblemFilter('')}
                    >
                      {t('workbench.allProblems')}
                    </button>
                    {issueTypeCounts.map(([code, count]) => (
                      <button
                        key={code}
                        type="button"
                        data-testid={`bottom-problem-filter-${code}`}
                        className={`bottom-panel-filter-chip${activeProblemFilter === code ? ' active' : ''}`}
                        onClick={() => setProblemFilter(activeProblemFilter === code ? '' : code)}
                      >
                        {ISSUE_TYPE_LABEL_KEYS[code] ? t(ISSUE_TYPE_LABEL_KEYS[code]) : code}
                        <span className="bottom-panel-filter-count">{formatNumber(count, i18n.language)}</span>
                      </button>
                    ))}
                  </div>
                )}
                <div className="bottom-panel-problem-actions">
                  {onFilterProblemsInList && problems.length > 0 && (
                    <button
                      type="button"
                      className="bottom-panel-action-btn"
                      data-testid="bottom-problems-filter-list"
                      onClick={() => onFilterProblemsInList(activeProblemFilter || 'any')}
                    >
                      {t('workbench.filterInList')}
                    </button>
                  )}
                  {onRecheckProblems && (
                    <button
                      type="button"
                      className="bottom-panel-action-btn"
                      data-testid="bottom-problems-recheck"
                      onClick={onRecheckProblems}
                    >
                      {t('workbench.recheck')}
                    </button>
                  )}
                </div>
              </div>
            )}
            {truncatedProblems && (
              <div className="bottom-panel-truncation" role="status" data-testid="bottom-problems-truncated">
                {t('workbench.problemsTruncated', {
                  shown: formatNumber(problems.length, i18n.language),
                  total: formatNumber(problemTotal, i18n.language),
                })}
              </div>
            )}
            {visibleProblems.length ? (
              <ul className="bottom-panel-list" data-testid="bottom-problem-list">
                {visibleProblems.map((problem, index) => {
                  const navigable = Boolean(problem.symbolId && onSelectProblem)
                  const key = problem.id || `${problem.source || 'problem'}:${index}`
                  const content = (
                    <>
                      <span className="bottom-panel-problem-source">{problem.source || 'app'}</span>
                      {problem.libraryName ? (
                        <span className="bottom-panel-problem-lib">{problem.libraryName}</span>
                      ) : null}
                      <span className="bottom-panel-problem-message">{problem.message}</span>
                      {navigable ? (
                        <span className="bottom-panel-problem-jump" aria-hidden="true">
                          <Icon name="chevronRight" size={12} />
                        </span>
                      ) : null}
                    </>
                  )
                  return (
                    <li key={key} className={`bottom-panel-problem severity-${problem.severity || 'error'}${navigable ? ' is-navigable' : ''}`}>
                      {navigable ? (
                        <button
                          type="button"
                          className="bottom-panel-problem-btn"
                          data-testid={`bottom-problem-jump-${problem.symbolId}`}
                          title={t('workbench.locateSymbol')}
                          onClick={() => onSelectProblem?.(problem)}
                        >
                          {content}
                        </button>
                      ) : content}
                    </li>
                  )
                })}
              </ul>
            ) : <span className="bottom-panel-empty bottom-panel-empty-padded">{t('workbench.noProblems')}</span>}
          </div>
        )}
      </div>
    </section>
  )
}
