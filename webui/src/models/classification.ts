import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { asApiError } from '../api.ts'
import { receiptHostChanged, statusConfirmsReceipt, type DataVersion } from '../lib/desktopSession.ts'
import { isMatchingReport, isObject, type MatchingReport } from '../lib/typeMatching.ts'
import type { LibraryScope } from './api-requests.ts'
import type { RefreshResult } from './workspace.ts'

export interface ClassificationScope {
  key: string
  label: string
  params: LibraryScope
}

export interface ClassificationStatus {
  known?: boolean
  stale?: boolean
  version?: DataVersion | null
}

export interface ClassificationSnapshot {
  scopeOpen: boolean
  result: MatchingReport | null
  refresh: RefreshResult | null
  busy: boolean
  canClose: boolean
  awaitingRefresh: boolean
}

export interface ClassificationMessages {
  scopeUnavailable(): string
  classifying(scopeLabel: string): string
  failed(error: string): string
  failedUnknown(): string
  invalidResponse(): string
  resultUnknown(error: string): string
}

export interface ClassificationModelDeps {
  classify(scope: LibraryScope): Promise<unknown>
  refreshMatchingViews(
    report: MatchingReport | null,
    previous: RefreshResult | null,
    restart: boolean,
  ): Promise<RefreshResult>
  beginMatchingWrite(): boolean
  endMatchingWrite(): void
  notify(message: string): void
  resetScope?(): void
  messages: ClassificationMessages
}

export function createClassificationModel(deps: ClassificationModelDeps) {
  let scopeOpen = false
  let result: MatchingReport | null = null
  let refresh: RefreshResult | null = null
  let writing = false
  let reading = false
  let awaitingRefresh = false
  let lastReport: MatchingReport | null = null
  let lastRefresh: RefreshResult | null = null
  let reconciledHost: string | null = null

  function snapshot(): ClassificationSnapshot {
    const busy = writing || reading
    return {
      scopeOpen,
      result,
      refresh,
      busy,
      canClose: !busy,
      awaitingRefresh,
    }
  }

  const store = createSnapshotStore(snapshot())
  const publish = () => store.set(snapshot())

  async function refreshViews(restart = false) {
    if (reading || !awaitingRefresh) return
    reading = true
    refresh = { status: 'pending' }
    publish()
    try {
      const outcome = await deps.refreshMatchingViews(lastReport, lastRefresh, restart === true)
      lastRefresh = outcome
      refresh = outcome
      awaitingRefresh = !outcome.discarded && outcome.status !== 'published'
    } catch (cause) {
      refresh = {
        status: 'failed',
        details: [{ source: 'classifying.sources.interface', error: asApiError(cause).message }],
      }
    } finally {
      reading = false
      publish()
    }
  }

  function reconcileStatus(status: ClassificationStatus) {
    if (reading || !awaitingRefresh) return
    if (
      status.version
      && receiptHostChanged(status, lastReport)
      && reconciledHost !== status.version.instance_id
    ) {
      reconciledHost = status.version.instance_id
      void refreshViews(true)
      return
    }
    if (!statusConfirmsReceipt(status, lastReport)) return
    const currentRefresh = lastRefresh
    if (
      !currentRefresh?.details?.some(
        item => item.source === 'classifying.sources.status' && item.status !== 'published',
      )
    ) {
      return
    }
    const details = currentRefresh.details.filter(item => item.source !== 'classifying.sources.status')
    const pending = details.some(item => item.status !== 'published')
    const nextRefresh: RefreshResult = { status: pending ? 'failed' : 'published', details }
    lastRefresh = nextRefresh
    awaitingRefresh = pending
    refresh = nextRefresh
    publish()
  }

  function openScope() {
    if (writing || reading) return
    if (awaitingRefresh && lastReport) {
      result = lastReport
      publish()
      return
    }
    deps.resetScope?.()
    scopeOpen = true
    publish()
  }

  function closeScope() {
    if (!scopeOpen) return
    scopeOpen = false
    deps.resetScope?.()
    publish()
  }

  function closeResult() {
    if (writing || reading) return false
    if (!result) return true
    result = null
    publish()
    return true
  }

  async function run(scope: ClassificationScope | undefined) {
    if (writing || reading || awaitingRefresh) return
    if (!scope) {
      deps.notify(deps.messages.scopeUnavailable())
      return
    }
    const scopeKey = scope.key
    const scopeLabel = scope.label
    const scopeParams: LibraryScope = { ...scope.params }
    if (!deps.beginMatchingWrite()) return
    writing = true
    scopeOpen = false
    deps.resetScope?.()
    result = null
    lastRefresh = null
    reconciledHost = null
    refresh = null
    publish()
    deps.notify(deps.messages.classifying(scopeLabel))
    try {
      let response: unknown
      try {
        response = await deps.classify(scopeParams)
      } catch (cause) {
        if (isObject(cause) && isMatchingReport(cause.payload)) response = cause.payload
        else throw cause
      }
      if (!isMatchingReport(response)) {
        if (
          isObject(response)
          && !response.summary
          && (response.ok === false || typeof response.error === 'string')
        ) {
          deps.notify(
            deps.messages.failed(
              typeof response.error === 'string' && response.error
                ? response.error
                : deps.messages.failedUnknown(),
            ),
          )
          return
        }
        throw new Error(deps.messages.invalidResponse())
      }
      // 有可信报告就保留真实提交计数，即使 ok:false 或 HTTP 非 2xx。
      const report: MatchingReport = { ...response, scopeKey, scopeLabel, scopeParams }
      lastReport = report
      awaitingRefresh = true
      result = report
      publish()
      await refreshViews()
    } catch (failure) {
      const cause = asApiError(failure)
      const rejected = cause.kind === 'http'
        && !cause.payload?.summary
        && cause.payload?.ok === false
        && typeof cause.payload.error === 'string'
      deps.notify(
        rejected
          ? deps.messages.failed(String(cause.payload?.error))
          : deps.messages.resultUnknown(cause.message),
      )
    } finally {
      writing = false
      publish()
      deps.endMatchingWrite()
    }
  }

  return {
    getSnapshot: store.getSnapshot,
    subscribe: store.subscribe,
    openScope,
    closeScope,
    closeResult,
    run,
    refreshViews,
    reconcileStatus,
  }
}
