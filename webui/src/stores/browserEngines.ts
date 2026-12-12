import i18next from 'i18next'
import { api } from '../api.ts'
import { createEditWriteCoordinator } from '../editing/write-coordinator.ts'
import { editingRuntime } from '../editing/runtime.ts'
import { createEditRefreshCoordinator } from '../lib/editRefresh.ts'
import { createStatusModel } from '../lib/desktopSession.ts'
import { createClassificationModel } from '../models/classification.ts'
import { createMatchingRefresh } from '../models/matching-refresh.ts'
import { createSymbolBrowser } from '../models/symbol-browser.ts'
import { notify } from '../stores/dialogStore.ts'
import type { SymbolBrowserStoreState } from '../stores/browserState.ts'

export function buildEngines(get: () => SymbolBrowserStoreState, set: (patch: Partial<SymbolBrowserStoreState>) => void) {
  const editCoordinator = createEditRefreshCoordinator()
  const statusModel = createStatusModel()
  const browser = createSymbolBrowser({
    read: api.symbolPage,
    verify: api.verifySymbolSelection,
    detail: api.symbol,
    onIntent: editCoordinator.mark,
    onError: () => notify(i18next.t('topbar.selectionReadFailed')),
  })

  const editWrites = createEditWriteCoordinator(editingRuntime, {
    history: () => get().refreshEditHistory(),
    libraries: () => get().loadLibrariesTracked(),
    symbols: () => browser.refresh(),
    notify: (key) => notify(i18next.t(key)),
  })

  const matchingRefresh = createMatchingRefresh({
    queryKey: () => JSON.stringify(browser.getSnapshot().query),
    status: () => statusModel.getSnapshot(),
    symbols: () => browser.refresh(),
    libraries: () => get().loadLibrariesTracked(),
    readStatus: () => get().loadStatusTracked(),
    begin: editWrites.begin,
    end: editWrites.end,
  })

  const classificationModel = createClassificationModel({
    classify: (scope) => api.classify(scope),
    refreshMatchingViews: (report, previous, restart) =>
      matchingRefresh.refreshMatchingViews(report, previous, restart),
    beginMatchingWrite: () => matchingRefresh.beginMatchingWrite(),
    endMatchingWrite: () => matchingRefresh.endMatchingWrite(),
    notify: (message) => notify(message),
    resetScope: () => set({ classifyScopeSelection: null }),
    messages: {
      scopeUnavailable: () => i18next.t('matching.scopeUnavailable'),
      classifying: (scopeLabel) => i18next.t('toast.classifying', { scope: scopeLabel }),
      failed: (error) => i18next.t('toast.failed', { error }),
      failedUnknown: () => i18next.t('toast.failedUnknown'),
      invalidResponse: () => i18next.t('classifying.invalidResponse'),
      resultUnknown: (error) => i18next.t('classifying.resultUnknown', { error }),
    },
  })

  return {
    browser,
    editCoordinator,
    editWrites,
    statusModel,
    matchingRefresh,
    classificationModel,
  }
}

export type BrowserEngines = ReturnType<typeof buildEngines>
