import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { createSymbolPageModel, symbolQuery } from './symbol-pages.ts'
import type { SymbolQuery, SymbolRow } from './symbol-response.ts'
import { parseVerification } from './symbol-response.ts'
import { emptySelection, normalizeSelection, selectAllIn, selectOnly, toggleSelection } from '../editing/selection-model.ts'
import type { ObjectSelection } from '../editing/selection-model.ts'
import { MAX_CLIPBOARD_ITEMS } from '../editing/limits.ts'

type PageModel = ReturnType<typeof createSymbolPageModel>
type Verification = Awaited<ReturnType<PageModel['verifySelection']>>
type Options = Parameters<typeof createSymbolPageModel>[0] & {
  detail(id: string, signal: AbortSignal): Promise<SymbolRow>
  onIntent(kind: 'selection' | 'query'): void
  onError(error: unknown): void
}

type LegacyQuery = { search?: string; targetLib?: string }

export function createSymbolRefresher<T>(load: (q: string, library: string) => T, getQuery: () => LegacyQuery | null) {
  return () => {
    const query = getQuery()
    return load(query?.search || '', query?.targetLib || '')
  }
}

export function selectAllQuery<T>({ resetTargetLib, refresh }: { resetTargetLib(id: string): void; refresh(): T }) {
  resetTargetLib('')
  return refresh()
}

export async function switchWorkspaceQuery<T>({ resetQuery, loadFresh, save, refresh }: {
  resetQuery(q: string, library: string): void
  loadFresh(q: string, library: string): unknown
  save(): unknown
  refresh(): T
}) {
  resetQuery('', '')
  await loadFresh('', '')
  await save()
  return refresh()
}

export function createSymbolBrowser({ detail, onIntent, onError, ...services }: Options) {
  const pages = createSymbolPageModel(services)
  let query = symbolQuery()
  let selection = emptySelection()
  let anchor: { id: string; index?: number; epoch: number } | null = null
  let verified: Verification | null = null
  let readSelected: SymbolRow | null = null
  let detailError: unknown = null
  let rangeRead: AbortController | null = null
  let background: AbortController | null = null
  let previousPages = pages.getSnapshot().pages
  let rows: SymbolRow[] = []
  let byId = new Map<string, SymbolRow>()

  function snapshot() {
    const page = pages.getSnapshot()
    if (previousPages !== page.pages) {
      previousPages = page.pages
      rows = [...page.pages.values()].flat()
      byId = new Map(rows.map(row => [row.id, row]))
    }
    const shown = page.key === JSON.stringify(query)
    const selected = shown && selection.activeId
      ? byId.get(selection.activeId) ?? (readSelected?.id === selection.activeId ? readSelected : null) : null
    const selectionWritable = shown && selection.ids.length > 0 && selection.ids.every(id => {
      const row = byId.get(id)
      return row ? row.locked !== true : !!verified?.matched.has(id) && !verified.locked.has(id)
    })
    const allLoaded = shown && page.total !== null && page.total > 0 && page.total <= MAX_CLIPBOARD_ITEMS
      && page.pages.get(0)?.length === page.total
    return { query, page, rows, selection, verified, selected, selectionWritable, allLoaded, shown, detailError }
  }
  const store = createSnapshotStore(snapshot())
  const publish = () => store.set(snapshot())

  function cancelSelectionReads() {
    rangeRead?.abort()
    background?.abort()
    verified = null
    readSelected = null
    detailError = null
  }

  function reconcile() {
    background?.abort()
    const { page, shown } = store.getSnapshot()
    if (!shown || page.loading || page.total === null || !selection.ids.length) return
    const own = selection
    const controller = new AbortController()
    background = controller
    const { signal } = controller
    const current = () => !signal.aborted && selection === own
    if (own.activeId && !byId.has(own.activeId)) {
      void detail(own.activeId, signal).then(row => {
        if (current() && row.id === own.activeId) { readSelected = row; publish() }
      }).catch(error => {
        if (current()) { detailError = error; publish(); onError(error) }
      })
    }
    if (own.ids.every(id => byId.has(id)) && anchor?.epoch === page.snapshotEpoch) return
    void pages.verifySelection(own.ids, own.anchorId, signal).then(result => {
      if (!current()) return
      verified = result
      if (own.anchorId && result.anchorIndex !== null)
        anchor = { id: own.anchorId, index: result.anchorIndex, epoch: page.snapshotEpoch }
      selection = normalizeSelection(own, result.matched)
      if (selection !== own) { readSelected = null; publish(); reconcile() }
      else publish()
    }).catch(error => { if (current()) onError(error) })
  }

  pages.subscribe(() => {
    if (pages.getSnapshot().snapshotEpoch !== store.getSnapshot().page.snapshotEpoch) cancelSelectionReads()
    publish()
    reconcile()
  })

  function replaceSelection(next: ObjectSelection) {
    cancelSelectionReads()
    selection = next
    publish()
    reconcile()
  }
  function clear() {
    onIntent('selection')
    anchor = null
    replaceSelection(emptySelection())
  }
  function setQuery(values: Partial<SymbolQuery>, { silent = false } = {}) {
    const merged: Partial<SymbolQuery> = { ...query, ...values }
    if ('issue_type' in values && !('issue_only' in values)) {
      merged.issue_only = values.issue_type === 'any'
    } else if ('issue_only' in values && !('issue_type' in values)) {
      merged.issue_type = values.issue_only ? 'any' : ''
    }
    const next = symbolQuery(merged)
    if (!silent) onIntent('query')
    if (JSON.stringify(next) === JSON.stringify(query)) return
    query = next
    cancelSelectionReads()
    if (!silent) { anchor = null; selection = emptySelection(); onIntent('selection') }
    if (pages.getSnapshot().key !== JSON.stringify(next)) pages.invalidate()
    else { publish(); reconcile() }
  }

  async function select(row: SymbolRow, { mode = 'single', index }: { mode?: 'single' | 'toggle' | 'range'; index?: number } = {}) {
    const { shown, page } = store.getSnapshot()
    if (!shown || !row?.id) return
    onIntent('selection')
    rangeRead?.abort()
    const anchorId = selection.anchorId || selection.activeId
    if (mode !== 'range' || !anchorId) {
      anchor = { id: row.id, index, epoch: page.snapshotEpoch }
      replaceSelection(mode === 'toggle' ? toggleSelection(selection, row.id) : selectOnly(row.id))
      return
    }
    const controller = new AbortController()
    rangeRead = controller
    const { signal } = controller
    try {
      const from = anchor?.id === anchorId && anchor.epoch === page.snapshotEpoch
        ? anchor.index : (await pages.verifySelection([], anchorId, signal)).anchorIndex
      if (signal.aborted) return
      if (from == null || index == null || !Number.isInteger(from) || !Number.isInteger(index))
        throw new Error('Missing range anchor')
      const ids = await pages.readRange(Math.min(from, index), Math.max(from, index), signal)
      if (!signal.aborted) replaceSelection({ ids, activeId: row.id, anchorId })
    } catch (error) { if (!signal.aborted) onError(error) }
  }
  function selectAll() {
    if (!store.getSnapshot().allLoaded) return
    onIntent('selection')
    replaceSelection(selectAllIn(pages.getSnapshot().pages.get(0)!.map(row => row.id)))
  }
  function refresh(q = query.q, library = query.library) {
    return pages.refresh({ ...query, q, library })
  }

  // The destination can differ from the visible query. The edit coordinator
  // publishes this page only after it has checked the user's current intent.
  async function readRefreshLocation(destination: SymbolQuery, ids: string[]) {
    const primaryId = ids[0] || ''
    try {
      const { page, commit } = await pages.readLocation(destination, primaryId)
      let matched = new Set(page.items.map(row => row.id))
      if (ids.some(id => !matched.has(id))) {
        const checked = parseVerification(await services.verify({ query: destination, ids }))
        if (checked.instance_id !== page.instance_id || checked.data_revision !== page.data_revision
            || checked.result_signature !== page.result_signature) return { status: 'superseded' } as const
        matched = new Set(checked.matched_ids)
      }
      return { status: 'published' as const, data: page.items, commit,
        selection: { selected: ids.filter(id => matched.has(id)), missing: ids.filter(id => !matched.has(id)) },
        location: { id: primaryId, index: page.located_index } }
    } catch (error) {
      return { status: 'failed' as const, error }
    }
  }
  return {
    pages, getSnapshot: store.getSnapshot, subscribe: store.subscribe, setQuery, select, selectAll,
    refresh, readRefreshLocation, clear, replaceSelection,
    switchWorkspace(id: string, save: () => unknown) {
      return switchWorkspaceQuery({
        resetQuery: (q, library) => { setQuery({ ...symbolQuery(), component_library_id: id, q, library }); clear() },
        loadFresh: refresh, save, refresh,
      })
    },
    showAll() { setQuery({ library: '', type_id: '', issue_only: false, issue_type: '' }); clear(); return refresh() },
    invalidate() { cancelSelectionReads(); pages.invalidate() },
  }
}
