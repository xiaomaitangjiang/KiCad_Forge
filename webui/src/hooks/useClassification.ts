import { useCallback, useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { isMatchingReport, isObject } from '../lib/typeMatching.ts'
import type { MatchingReport } from '../lib/typeMatching.ts'
import { receiptHostChanged, statusConfirmsReceipt } from '../lib/desktopSession.ts'
import type { useStatus } from './useData.ts'
import type { RefreshResult } from '../models/workspace.ts'
import type { useSymbolScope } from './useSymbolScope.ts'
interface Options {
  classifyScope: ReturnType<typeof useSymbolScope>
  status: ReturnType<typeof useStatus>['status']
  refreshMatchingViews(report: MatchingReport | null, previous: RefreshResult | null, restart: boolean): Promise<RefreshResult>
  beginMatchingWrite(): boolean
  endMatchingWrite(): void
  toastMsg(message: string): void
}
export function useClassification({classifyScope, refreshMatchingViews, status, beginMatchingWrite, endMatchingWrite, toastMsg}: Options) {
  const { t } = useTranslation()
  const [classifyResult, setClassifyResult] = useState<MatchingReport | null>(null)
  const [showClassifyScope, setShowClassifyScope] = useState(false)
  const [classifyRefresh, setClassifyRefresh] = useState<RefreshResult | null>(null)
  const classifyLock = useRef(false)
  const classifyReadLock = useRef(false)
  const classifyAwaitingRefresh = useRef(false)
  const classifyLastReport = useRef<(MatchingReport) | null>(null)
  const classifyLastRefresh = useRef<(RefreshResult) | null>(null)
  const classifyReconciledHost = useRef<(string) | null>(null)

  const refreshClassifyViews = useCallback(async (restart = false) => {
    if (classifyReadLock.current || !classifyAwaitingRefresh.current) return
    classifyReadLock.current = true
    setClassifyRefresh({ status: 'pending' })
    try {
      const result = await refreshMatchingViews(classifyLastReport.current, classifyLastRefresh.current, restart === true)
      classifyLastRefresh.current = result
      setClassifyRefresh(result)
      classifyAwaitingRefresh.current = !result.discarded && result.status !== 'published'
    } catch (cause) {
      setClassifyRefresh({ status: 'failed', details: [{ source: 'classifying.sources.interface', error: asApiError(cause).message }] })
    } finally { classifyReadLock.current = false }
  }, [refreshMatchingViews])

  useEffect(() => {
    if (classifyReadLock.current || !classifyAwaitingRefresh.current) return
    if (status.version && receiptHostChanged(status, classifyLastReport.current)
        && classifyReconciledHost.current !== status.version.instance_id) {
      classifyReconciledHost.current = status.version.instance_id
      void refreshClassifyViews(true)
      return
    }
    if (!statusConfirmsReceipt(status, classifyLastReport.current)) return
    const refresh = classifyLastRefresh.current
    if (!refresh?.details?.some(item => item.source === 'classifying.sources.status'
        && item.status !== 'published')) return
    const details = refresh.details.filter(item => item.source !== 'classifying.sources.status')
    const pending = details.some(item => item.status !== 'published')
    const result = { status: pending ? 'failed' : 'published', details }
    classifyLastRefresh.current = result
    classifyAwaitingRefresh.current = pending
    setClassifyRefresh(result)
  }, [status, classifyRefresh, refreshClassifyViews])

  function openClassify() {
    if (classifyLock.current || classifyReadLock.current) return
    if (classifyAwaitingRefresh.current && classifyLastReport.current) {
      setClassifyResult(classifyLastReport.current)
      return
    }
    classifyScope.setSelection(null)
    setShowClassifyScope(true)
  }

  async function classify() {
    if (classifyLock.current || classifyReadLock.current || classifyAwaitingRefresh.current) return
    if (!classifyScope.scope) {
      toastMsg(t('matching.scopeUnavailable'))
      return
    }
    const { key: scopeKey, params: scope, label: scopeLabel } = classifyScope.scope
    if (!beginMatchingWrite()) return
    classifyLock.current = true
    setShowClassifyScope(false)
    classifyScope.setSelection(null)
    setClassifyResult(null)
    classifyLastRefresh.current = null
    classifyReconciledHost.current = null
    setClassifyRefresh(null)
    toastMsg(t('toast.classifying', { scope: scopeLabel }))
    try {
      let r
      try { r = await api.classify(scope) }
      catch (cause) {
        if (isObject(cause) && isMatchingReport(cause.payload)) r = cause.payload
        else throw cause
      }
      if (!isMatchingReport(r)) {
        if (isObject(r) && !r.summary && (r?.ok === false || typeof r?.error === 'string')) {
          toastMsg(t('toast.failed', { error: r.error || t('toast.failedUnknown') }))
          return
        }
        throw new Error(t('classifying.invalidResponse'))
      }
      // 有可信报告就保留真实提交计数，即使 ok:false 或 HTTP 非2xx。
      const report = { ...r, scopeKey, scopeLabel }
      classifyLastReport.current = report
      classifyAwaitingRefresh.current = true
      setClassifyResult(report)
      await refreshClassifyViews()
    } catch (failure) {
      const cause = asApiError(failure)
      const rejected = cause.kind === 'http' && !cause.payload?.summary
        && cause.payload?.ok === false && typeof cause.payload.error === 'string'
      toastMsg(rejected ? t('toast.failed', { error: cause.payload?.error })
        : t('classifying.resultUnknown', { error: asApiError(cause).message }))
    } finally {
      classifyLock.current = false
      endMatchingWrite()
    }
  }
  return {classifyResult, setClassifyResult, showClassifyScope, setShowClassifyScope, classifyRefresh,
    refreshClassifyViews, openClassify, classify, classifyLock, classifyReadLock}
}
