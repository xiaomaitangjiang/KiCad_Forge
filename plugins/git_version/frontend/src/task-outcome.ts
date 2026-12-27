// Pure presentation of a Git write task outcome for the primary sidebar.
//
// The host marks a failed write as uncertain when the backend was interrupted
// after it may already have changed the repository. That flag must stay
// separate from the original task state/error/output, and the only actions it
// offers are read-only checks. Never turn uncertainty into a write retry here.

export type TaskOutcomeLanguage = 'zh' | 'en'

/** Structural subset of the host TaskSnapshot needed by the panel. */
export interface TaskOutcomeSource {
  state?: unknown
  error?: unknown
  result?: unknown
  uncertain?: unknown
}

/** Verification is deliberately limited to reads; commit/init are not actions. */
export type TaskVerificationActionId = 'status' | 'history'

export interface TaskVerificationAction {
  id: TaskVerificationActionId
  label: string
}

export interface TaskOutcome {
  /** True only when the host explicitly marks this task uncertain. */
  uncertain: boolean
  /** Original task state, never replaced with a synthetic "uncertain" state. */
  state: string
  /** Original task error, preserved verbatim. */
  error: string
  /** Original result.output, preserved verbatim. */
  output: string
  /**
   * Text for the existing result line. An uncertain write keeps both error and
   * output; an ordinary task keeps the historical error-first, succeeded-only output.
   */
  resultText: string
  /** Empty unless the task is uncertain. */
  title: string
  /** Empty unless the task is uncertain. */
  detail: string
  /** Empty unless the task is uncertain; keeps the original state visible. */
  stateLabel: string
  /** Empty unless the task is uncertain. */
  readOnlyNote: string
  /** Empty unless the task is uncertain. Status/history are both read-only. */
  verifyActions: TaskVerificationAction[]
}

function asText(value: unknown): string {
  return typeof value === 'string' ? value : ''
}

/**
 * Describe a Git task without hiding its original state, error or output.
 * This function is pure: callers supply the language and render the result.
 */
export function describeTaskOutcome(
  task: TaskOutcomeSource | null | undefined,
  language: TaskOutcomeLanguage,
): TaskOutcome {
  const source = task && typeof task === 'object' ? task : null
  const uncertain = source?.uncertain === true
  const state = asText(source?.state)
  const error = asText(source?.error)
  const result = source?.result && typeof source.result === 'object'
    ? source.result as Record<string, unknown>
    : null
  const output = asText(result?.output)
  const parts = [error, output].filter((part) => part !== '')
  // An uncertain outcome must keep every original detail: a timeout can carry
  // both a diagnostic error and a partial output, and neither may be dropped.
  // Ordinary tasks keep the long-standing error-first, succeeded-only output.
  const resultText = uncertain ? parts.join('\n') : error || (state === 'succeeded' ? output : '')

  if (!uncertain) {
    return {
      uncertain: false,
      state,
      error,
      output,
      resultText,
      title: '',
      detail: '',
      stateLabel: '',
      readOnlyNote: '',
      verifyActions: [],
    }
  }

  const zh = language === 'zh'
  const shownState = state || (zh ? '未知' : 'unknown')
  return {
    uncertain: true,
    state,
    error,
    output,
    resultText,
    title: zh ? '结果待核对' : 'Result needs review',
    stateLabel: zh ? `状态：${shownState}` : `State: ${shownState}`,
    detail: zh
      ? `写入结果不确定：任务状态为“${shownState}”，但写入是否已经生效无法确认。请先只读刷新状态和历史核对；不要重复提交或初始化仓库。`
      : `Write outcome is uncertain: the task reported “${shownState}”, but whether the write took effect cannot be confirmed. Refresh status and history (read-only) first; do not commit or initialize again.`,
    readOnlyNote: zh ? '只读核对，不会提交或初始化' : 'Read-only check; it does not commit or initialize',
    verifyActions: [
      { id: 'status', label: zh ? '刷新状态' : 'Refresh status' },
      { id: 'history', label: zh ? '刷新历史' : 'Refresh history' },
    ],
  }
}

export interface DefaultModeErrorSummary {
  /** Concise human-friendly summary for default (non-developer) mode. */
  summary: string
  /** Original raw error text for optional expandable diagnostics (empty if redundant). */
  detail: string
}

/**
 * Translate common Git failure outputs into concise, actionable default-mode
 * messages while keeping the original text behind a collapsible detail block.
 * Uncertain writes are never rewritten here (FW-027).
 */
export function summarizeDefaultModeError(
  task: TaskOutcomeSource | null | undefined,
  language: TaskOutcomeLanguage,
): DefaultModeErrorSummary | null {
  const source = task && typeof task === 'object' ? task : null
  if (!source || source.uncertain === true) return null
  if (asText(source.state) !== 'failed') return null
  const result = source.result && typeof source.result === 'object'
    ? source.result as Record<string, unknown>
    : null
  const code = asText(result?.code).toLowerCase()
  const error = asText(source.error) || asText(result?.error)
  const output = asText(result?.output)
  const raw = [error, output].filter((part) => part !== '').join('\n').trim()
  if (!raw) return null

  const zh = language === 'zh'
  const pick = (zhText: string, enText: string): DefaultModeErrorSummary => ({
    summary: zh ? zhText : enText,
    detail: raw,
  })

  if (code === 'rejected_non_ff' || /non-fast-forward|fetch first|\[rejected\]/i.test(raw)) {
    return pick(
      '远程有新的提交，请先点击 Fetch 和 Merge 合并后再推送。',
      'The remote has newer commits. Fetch and merge first, then push again.',
    )
  }
  if (code === 'no_remote' || /no configured push destination|does not appear to be a git repository|no such remote/i.test(raw)) {
    return pick(
      '当前仓库尚未关联远程仓库，请先点击「远程」添加仓库地址。',
      'No remote repository is configured. Open Remotes to add a remote URL first.',
    )
  }
  if (/no upstream branch|has no upstream/i.test(raw)) {
    return pick(
      '当前分支尚未关联远程分支，请先设置远程分支后再操作。',
      'The current branch has no upstream branch configured.',
    )
  }
  if (code === 'destination_not_empty' || /not an empty directory|already exists and is not an empty/i.test(raw)) {
    return pick(
      '目标目录不为空，请选择一个空目录后再克隆。',
      'The target folder is not empty. Choose an empty folder to clone into.',
    )
  }
  if (code === 'not_initialized' || /not a git repository/i.test(raw)) {
    return pick(
      '当前目录尚未初始化 Git 仓库。',
      'This folder is not a Git repository yet.',
    )
  }
  if (code === 'git_unavailable' || /未找到\s*git|git.*not found/i.test(raw)) {
    return pick(
      '未检测到 Git 工具，请确认系统已安装 Git 并重启应用。',
      'Git is not available. Make sure Git is installed and restart the app.',
    )
  }
  if (code === 'timeout' || /timed out|超时/i.test(raw)) {
    return pick(
      'Git 操作超时，请检查网络或代理设置后重试。',
      'The Git operation timed out. Check your network or proxy settings and try again.',
    )
  }
  if (
    code === 'auth_failed'
    || /authentication failed|could not read username|could not read password|permission denied|publickey|invalid username or token|access denied|\b401\b|\b403\b/i.test(raw)
  ) {
    return pick(
      '身份验证或仓库权限失败，请检查凭据、SSH 密钥或访问权限。',
      'Authentication or repository permission failed. Check your credentials, SSH key, or access rights.',
    )
  }
  if (/could not resolve host|unable to access|failed to connect|network is unreachable|connection refused|connection reset|ssl|tls/i.test(raw)) {
    return pick(
      '无法连接远程仓库，请检查网络、代理或仓库地址是否正确。',
      'Could not reach the remote repository. Check your network, proxy, or repository URL.',
    )
  }

  if (!raw.includes('\n') && raw.length <= 120 && !/^(fatal|error|hint):/i.test(raw)) {
    return { summary: raw, detail: '' }
  }
  return pick(
    '操作未完成，请展开查看详细错误信息。',
    'The operation did not complete. Expand details to inspect the error.',
  )
}
