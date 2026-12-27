import { useLayoutEffect, useState, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { sameMatchingContent, validateMatchingDraft, translateMatchingMessage } from '../lib/typeMatching.ts'
import { createTypeMatchingModel, type MatchingOptions } from '../models/type-matching.ts'
export type { MatchingOptions }

export function useTypeMatching(options: MatchingOptions) {
  const { t } = useTranslation()
  const { typeMap, scope } = options
  const [model] = useState(() => createTypeMatchingModel(options))
  const state = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  useLayoutEffect(() => model.dispose, [model])
  useLayoutEffect(() => { void model.configure(options) })
  const { edit, setSample, discard, preview, save, apply, reload, read, refreshCommitted } = model
  const dirty = !!state.draft && !sameMatchingContent(state.draft, state.saved)
  const validation = state.draft ? validateMatchingDraft(state.draft, typeMap, true) : ''
  const entryId = (typeof validation === 'object' && validation.params.entryId) || (typeof state.error === 'object' && state.error.params.entryId)
    || (typeof state.error === 'string' ? state.error.match(/\(id '([^']+)'\)/)?.[1] : null)
  const issueEntry = typeof entryId === "string" ? entryId : null
  return { ...state, issueEntry, error: translateMatchingMessage(state.error, t), notice: translateMatchingMessage(state.notice, t),
    dirty, validation: translateMatchingMessage(validation, t), edit, setSample, discard, previewSample: () => preview('sample'),
    previewDatabase: () => preview('database'), save, apply, reload, retryRead: () => read(), refreshCommitted,
    canSave: state.healthy && dirty && !state.loading && !state.busy && !state.barrier && !validation,
    canApply: !!scope && state.healthy && !!state.saved && !dirty && !state.loading && !state.busy && !state.barrier && !validation,
    canClose: model.canClose }
}
