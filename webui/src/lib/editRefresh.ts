// Post-commit read-only refresh (R6).
//
// A successful paste/move/undo/redo only means the write committed. The UI may
// still show the old list if one of the follow-up reads fails. This module keeps
// the outcome classification and UUID selection pure so the App can:
//   - show success only when every required read actually published;
//   - keep the previous data and offer a read-only retry after a failure;
//   - select new/restored objects by UUID only after the list published.

import { committedRefreshOutcome } from './typeMatching.ts'

import { createSnapshotStore } from '@kiforge/plugin-sdk'
import type { SymbolRow } from '../models/symbol-response.ts'

type Outcome = 'published' | 'failed' | 'superseded'
type Query = { search?: string; targetLib?: string }
interface Context { attempt: number; intentEpoch: number; selectionEpoch: number; noticeEpoch: number; workspaceId: string; route: string }
export interface RefreshRequest {
  kind: string
  query: Query
  ids: string[]
  targetLibraryId: string
  locate: boolean
  requireAll: boolean
  successKey?: string | null
  successParams?: Record<string, unknown>
}
interface Notice extends RefreshRequest { attempt: number; status: Outcome | 'refreshing'; error: string; context?: Context; missingCount?: number }
interface PublishedPage {
  status: 'published'
  data: SymbolRow[]
  commit?(): boolean
  selection?: { selected: string[]; missing: string[] }
  location?: { id: string; index?: number | null }
}
type PageRead = PublishedPage | { status: 'failed'; error: unknown } | { status: 'superseded' }
interface Flow {
  request: RefreshRequest
  attempt: number
  readContext(): Context
  getNoticeAttempt(): number | null
  reads: {
    symbols(q: string, library: string): Promise<PageRead>
    status(): Promise<unknown>
    libraries(): Promise<unknown>
    history(): Promise<unknown>
  }
  present: {
    pending(notice: Notice): void
    failed(notice: Notice): void
    clear(attempt: number): void
    applyQuery(id: string): void
    select(ids: string[], location?: PublishedPage['location']): void
  }
  toast?(message: string): void
  translate?(key: string, params?: Record<string, unknown>): string
  selectable?: typeof selectableCommitIds
}
interface ReadDetail { source: string; status: Outcome; error: string }

/** Reads that must publish before the view counts as synchronized. */
export const EDIT_REFRESH_SOURCES = Object.freeze(['symbols', 'libraries', 'status', 'history'])

/** Normalize a refresh result into the shape rendered by the App. */
export function describeEditRefresh(results: PromiseSettledResult<unknown>[]) {
  const report: { status: Outcome; details: ReadDetail[] } = committedRefreshOutcome(results, EDIT_REFRESH_SOURCES)
  const failed = report.details.filter((detail) => detail.status === 'failed')
  const superseded = report.details.filter((detail) => detail.status === 'superseded')
  return {
    status: report.status,
    details: report.details,
    failedSources: failed.map((detail) => detail.source),
    supersededSources: superseded.map((detail) => detail.source),
    error: failed.map((detail) => detail.error).filter(Boolean).join('; '),
  }
}

/**
 * UUIDs that are actually selectable in the published list.
 *
 * When locating a committed target, pass its library id: a UUID that exists in
 * another library must not be selected under the new target. Missing ids are
 * returned separately so the caller can report an incomplete refresh instead
 * of silently selecting fewer objects.
 */
export function selectableCommitIds(symbols: SymbolRow[], ids: string[], libraryId = '') {
  const wanted = [...new Set((Array.isArray(ids) ? ids : []).filter((id) => typeof id === 'string' && id))]
  const rows = Array.isArray(symbols) ? symbols : []
  const byId = new Map(rows
    .filter((row) => row && typeof row.id === 'string' && row.id)
    .map((row) => [row.id, row]))
  const selected = []
  const missing = []
  for (const id of wanted) {
    const row = byId.get(id)
    if (!row || (libraryId && row.library_id !== libraryId)) missing.push(id)
    else selected.push(id)
  }
  return { selected, missing }
}

/** True when any required source failed; superseded reads are not failures. */
export function editRefreshFailed(report: { status: string } | null) {
  return report?.status === 'failed'
}

// ---- Post-commit refresh ownership (N1) ----------------------------------
//
// A refresh is read-only, but it was planned against the query/workspace/route
// the user had when the write committed. Every user query change, workspace or
// center-page switch and every newer refresh makes that plan obsolete: the old
// flow must not publish its list, rewrite the search/target library, select an
// object, clear a newer notice or toast success. These helpers keep the frozen
// identity and the comparisons pure so the App and node tests share one rule.

function text(value: unknown) {
  return typeof value === 'string' ? value : ''
}

/**
 * Monotonic refresh attempt allocator.
 *
 * The attempt is ownership identity, not a property of the currently visible
 * notice: clearing/dismissing a notice must never let a later refresh reuse an
 * older id while that older flow is still in flight. Callers keep the previous
 * value in a dedicated ref and never derive it from notice state.
 */
export function nextEditRefreshAttempt(previous: number) {
  return (Number.isSafeInteger(previous) && previous >= 0 ? previous : 0) + 1
}

/** Normalize the query carried by an edit-refresh request. */
export function editRefreshQuery(query?: Query) {
  return { search: text(query?.search), targetLib: text(query?.targetLib) }
}

/**
 * Freeze the identity a refresh attempt owns. Attempt is the App's notice
 * attempt; intentEpoch covers user query/filter/workspace/route changes, while
 * noticeEpoch lets a dismissed notice invalidate a late flow. selectionEpoch is
 * kept separately: a user selection change only suppresses the auto-selection,
 * not the already-requested list publication.
 */
export function captureEditRefreshOwnership({ attempt, request, context }: { attempt: number; request: RefreshRequest; context: Context }) {
  return Object.freeze({
    attempt,
    intentEpoch: context?.intentEpoch ?? 0,
    workspaceId: text(context?.workspaceId),
    route: text(context?.route),
    noticeEpoch: context?.noticeEpoch ?? 0,
    selectionEpoch: context?.selectionEpoch ?? 0,
    query: Object.freeze(editRefreshQuery(request?.query)),
  })
}

/** True while this attempt is still the newest one for the same user intent. */
export function editRefreshOwnershipHolds(ownership: Context, context: Context) {
  return Boolean(ownership && context)
    && ownership.attempt === context.attempt
    && ownership.intentEpoch === context.intentEpoch
    && ownership.workspaceId === text(context.workspaceId)
    && ownership.route === text(context.route)
    && ownership.noticeEpoch === context.noticeEpoch
}

/** Compare only the user intent (not notice attempts/selection). */
export function sameEditRefreshIntent(left?: Context, right?: Context) {
  return !!left && !!right
    && left.intentEpoch === (right.intentEpoch ?? 0)
    && left.workspaceId === text(right.workspaceId)
    && left.route === text(right.route)
}

/**
 * Plan the read-only retry for a failed refresh. If the user's query/workspace/
 * route changed after the failure, retry only re-reads the current view; it must
 * not reuse the failed request's query, target library, locate step or success
 * toast. When the intent is unchanged the original read-only request (same ids,
 * locate and success key) is safe to replay.
 */
export function planEditRefreshRetry(notice: Notice | null, { query, context }: { query?: Query; context?: Context } = {}) {
  if (!notice || notice.status === 'refreshing') return null
  const reused = sameEditRefreshIntent(notice.context, context)
    && (notice.context?.selectionEpoch ?? 0) === (context?.selectionEpoch ?? 0)
  const common = {
    kind: notice.kind,
    targetLibraryId: text(notice.targetLibraryId),
  }
  if (!reused) {
    return {
      reused: false,
      request: {
        ...common,
        ids: [],
        query: editRefreshQuery(query),
        locate: false,
        requireAll: false,
        successKey: null,
        successParams: undefined,
      },
    }
  }
  return {
    reused: true,
    request: {
      ...common,
      ids: Array.isArray(notice.ids) ? [...notice.ids] : [],
      query: editRefreshQuery(notice.query),
      locate: notice.locate === true,
      requireAll: notice.requireAll === true,
      successKey: notice.successKey || null,
      successParams: notice.successParams,
    },
  }
}

/**
 * Run one post-commit refresh against a frozen ownership snapshot.
 *
 * Stage the versioned symbol page alongside the other readbacks. The page
 * model commits it only while both its query generation and the edit's view
 * ownership still hold.
 */
export async function runEditRefreshFlow({
  request,
  attempt,
  readContext,
  getNoticeAttempt,
  reads,
  present,
  toast = () => {},
  translate = (key) => key,
  selectable = selectableCommitIds,
}: Flow) {
  if (!request || !reads || !present) throw new TypeError('edit refresh flow needs request, reads and present')
  const pending: Notice = { ...request, attempt, status: 'refreshing', error: '' }
  present.pending(pending)
  const ownership = captureEditRefreshOwnership({ attempt, request, context: readContext() })
  const query = ownership.query
  const owns = () => editRefreshOwnershipHolds(ownership, readContext())
    && getNoticeAttempt() === attempt
  const release = () => present.clear(attempt)

  const results = await Promise.allSettled([
    Promise.resolve().then(() => reads.symbols(query.search, query.targetLib)),
    Promise.resolve().then(() => reads.libraries()),
    Promise.resolve().then(() => reads.status()),
    Promise.resolve().then(() => reads.history()),
  ])
  const report = describeEditRefresh(results)
  if (!owns()) {
    release()
    return { ...report, status: 'superseded', reason: 'ownership' }
  }
  if (report.status !== 'published') {
    const error = report.error || translate('toast.failedUnknown')
    present.failed({ ...request, attempt, status: report.status, error, context: readContext() })
    toast(report.status === 'failed'
      ? translate('topbar.commitRefreshFailed', { error })
      : translate('topbar.commitRefreshSuperseded'))
    return report
  }

  if (results[0].status !== 'fulfilled' || results[0].value.status !== 'published')
    throw new Error('Inconsistent symbol refresh outcome')
  const publish = results[0].value
  const { selected, missing } = publish.selection
    ?? selectable(publish.data, request.ids, request.targetLibraryId || '')
  if (missing.length > 0 && request.requireAll) {
    const error = translate('topbar.commitRefreshMissing', { count: missing.length })
    present.failed({ ...request, attempt, status: 'failed', error, missingCount: missing.length, context: readContext() })
    toast(error)
    return { ...report, status: 'failed' }
  }
  if (publish.commit && !publish.commit()) {
    release()
    return { ...report, status: 'superseded', reason: 'ownership' }
  }
  if (request.locate) present.applyQuery(request.targetLibraryId || '')
  if (selected.length > 0 && readContext().selectionEpoch === ownership.selectionEpoch) {
    present.select(selected, publish.location)
  }
  if (!owns()) {
    release()
    return { ...report, status: 'superseded', reason: 'ownership' }
  }
  release()
  if (request.successKey) toast(translate(request.successKey, request.successParams || {}))
  return report
}

export function createEditRefreshCoordinator() {
  const notices = createSnapshotStore<Notice | null>(null)
  let attempt = 0
  const intent = { workspaceId: '', route: '', intentEpoch: 0, selectionEpoch: 0, noticeEpoch: 0 }
  const readContext = (): Context => ({ ...intent, attempt: notices.getSnapshot()?.attempt ?? 0 })
  function clear(id: number) {
    if (notices.getSnapshot()?.attempt === id) notices.set(null)
  }
  return {
    getSnapshot: notices.getSnapshot, subscribe: notices.subscribe, readContext,
    mark(kind: 'selection' | 'query') { if (kind === 'selection') intent.selectionEpoch++; else intent.intentEpoch++ },
    setView(workspaceId: string, route: string) { intent.workspaceId = workspaceId; intent.route = route },
    run(request: RefreshRequest, reads: Flow['reads'], present: Pick<Flow['present'], 'applyQuery' | 'select'>,
        toast: Flow['toast'], translate: Flow['translate']) {
      attempt = nextEditRefreshAttempt(attempt)
      return runEditRefreshFlow({ request, attempt, readContext, getNoticeAttempt: () => notices.getSnapshot()?.attempt ?? null,
        reads, present: { ...present, pending: notices.set, failed: notices.set, clear }, toast, translate })
    },
    retry(query: Query) { return planEditRefreshRetry(notices.getSnapshot(), { query, context: readContext() })?.request },
    dismiss() { intent.noticeEpoch++; notices.set(null) },
  }
}
