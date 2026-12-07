import { asApiError } from '../api.ts'
import { REASON_KEYS } from './reasons.ts'

interface Result {
  commandId: string
  status?: string
  operation?: unknown
  count?: unknown
  reason?: string
  error?: unknown
}
type Translate = (key: string, params?: Record<string, unknown>) => string

const failureKeys: Record<string, string> = {
  clipboardUnavailable: 'topbar.clipboardUnavailable',
  clipboardTooLarge: 'topbar.clipboardTooLarge',
  clipboardEmpty: 'topbar.clipboardNoEnvelope',
  clipboardFormat: 'topbar.clipboardBadEnvelope',
  target_not_found: 'topbar.pasteNoTarget',
  target_not_writable: 'topbar.pasteNoTarget',
  invalid_token: 'topbar.cutExpired',
  source_changed: 'topbar.sourceChanged',
  conflict: 'topbar.sourceChanged',
  operation_conflict: 'topbar.operationConflict',
  history_empty: 'topbar.undoEmpty',
  history_conflict: 'topbar.editConflict',
}

export function editFeedback(result: Result, t: Translate): string | null {
  if (result.status === 'done' && result.operation === 'copy')
    return t('topbar.copiedSymbols', { count: result.count })
  if (result.status === 'stale') return t('topbar.editStaleTarget')
  if (result.status === 'disabled') {
    const reason = result.reason || ''
    return t(REASON_KEYS[reason] || 'topbar.editNoTarget')
  }
  if (result.status !== 'failed') return null
  const error = asApiError(result.error)
  if (error.code === 'aborted') return t(result.commandId === 'cut' ? 'topbar.cutAborted' : 'topbar.pasteAborted')
  if (error.code === 'clipboardDenied') return t('topbar.clipboardDenied', { error: error.message || t('topbar.failedUnknown') })
  const key = failureKeys[error.code || '']
  return key ? t(key) : t('topbar.editCommandFailed', { command: t('topbar.' + result.commandId) })
}
