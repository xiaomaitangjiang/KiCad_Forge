import { useCallback, useEffect, useRef, useState, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { api } from '../api.ts'
import type { MatchingReport } from '../lib/typeMatching.ts'
import { createClassificationModel } from '../models/classification.ts'
import type { RefreshResult } from '../models/workspace.ts'
import type { useStatus } from './useData.ts'
import type { useSymbolScope } from './useSymbolScope.ts'

interface Options {
  classifyScope: ReturnType<typeof useSymbolScope>
  status: ReturnType<typeof useStatus>['status']
  refreshMatchingViews(report: MatchingReport | null, previous: RefreshResult | null, restart: boolean): Promise<RefreshResult>
  beginMatchingWrite(): boolean
  endMatchingWrite(): void
  toastMsg(message: string): void
}

export function useClassification({
  classifyScope, refreshMatchingViews, status, beginMatchingWrite, endMatchingWrite, toastMsg,
}: Options) {
  const { t } = useTranslation()
  const live = useRef({ classifyScope, refreshMatchingViews, beginMatchingWrite, endMatchingWrite, toastMsg, t })
  live.current = { classifyScope, refreshMatchingViews, beginMatchingWrite, endMatchingWrite, toastMsg, t }

  const [model] = useState(() => createClassificationModel({
    classify: scope => api.classify(scope),
    refreshMatchingViews: (report, previous, restart) =>
      live.current.refreshMatchingViews(report, previous, restart),
    beginMatchingWrite: () => live.current.beginMatchingWrite(),
    endMatchingWrite: () => live.current.endMatchingWrite(),
    notify: message => live.current.toastMsg(message),
    resetScope: () => live.current.classifyScope.setSelection(null),
    messages: {
      scopeUnavailable: () => live.current.t('matching.scopeUnavailable'),
      classifying: scopeLabel => live.current.t('toast.classifying', { scope: scopeLabel }),
      failed: error => live.current.t('toast.failed', { error }),
      failedUnknown: () => live.current.t('toast.failedUnknown'),
      invalidResponse: () => live.current.t('classifying.invalidResponse'),
      resultUnknown: error => live.current.t('classifying.resultUnknown', { error }),
    },
  }))

  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)

  useEffect(() => {
    model.reconcileStatus(status)
  }, [model, status, snapshot.refresh])

  const openClassify = useCallback(() => model.openScope(), [model])
  const closeClassifyScope = useCallback(() => model.closeScope(), [model])
  const closeClassifyResult = useCallback(() => model.closeResult(), [model])
  const classify = useCallback(() => model.run(live.current.classifyScope.scope), [model])
  const refreshClassifyViews = useCallback((restart = false) => model.refreshViews(restart), [model])

  return {
    classifyResult: snapshot.result,
    showClassifyScope: snapshot.scopeOpen,
    classifyRefresh: snapshot.refresh,
    classifyBusy: snapshot.busy,
    canCloseClassifyResult: snapshot.canClose,
    openClassify,
    closeClassifyScope,
    closeClassifyResult,
    classify,
    refreshClassifyViews,
  }
}
