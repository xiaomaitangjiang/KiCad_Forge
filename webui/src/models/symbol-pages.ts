import { parsePage, parseVerification } from './symbol-response.ts'
import type { Facets, PageRequest, RowPage, SymbolQuery, SymbolRow, SymbolSortBy, SymbolSortDir, SymbolVersion, TypeCount, VerifyRequest } from './symbol-response.ts'

interface PageSnapshot {
  key: string | null
  pages: Map<number, SymbolRow[]>
  total: number | null
  facets: Facets | null
  facetsCurrent: boolean
  error: unknown
  loading: boolean
  snapshotEpoch: number
  version: SymbolVersion | null
  sidebarTypeCounts: TypeCount[] | null
  sidebarTypeScope: string | null
}

type PageOutcome = { status: 'published'; data: SymbolRow[]; page: RowPage }
  | { status: 'superseded' } | { status: 'failed'; error: unknown }

interface PageServices {
  read: (request: PageRequest, signal?: AbortSignal) => Promise<unknown>
  verify: (request: VerifyRequest, signal?: AbortSignal) => Promise<unknown>
  pageSize?: number
  maxPages?: number
}

export const SYMBOL_PAGE_SIZE = 200
const MAX_IDS_PER_REQUEST = 500

const VALID_SORT_BY = new Set<SymbolSortBy>(['name', 'pins', 'type', 'footprint', 'mpn', 'status'])

export function symbolQuery(query: Partial<SymbolQuery> = {}): SymbolQuery {
  const issue_type = typeof query.issue_type === 'string'
    ? query.issue_type
    : (query.issue_only === true ? 'any' : '')
  const issue_only = issue_type === 'any'
  const sort_by: SymbolSortBy = query.sort_by && VALID_SORT_BY.has(query.sort_by) ? query.sort_by : 'name'
  const sort_dir: SymbolSortDir = query.sort_dir === 'desc' ? 'desc' : 'asc'
  return {
    q: query.q || '',
    library: query.library || '',
    component_library_id: query.component_library_id || '',
    type_id: query.type_id || '',
    issue_only,
    issue_type,
    sort_by,
    sort_dir,
  }
}

export function symbolTypeScope(query: Partial<SymbolQuery>) {
  return JSON.stringify([query.component_library_id || '', query.library || '', query.q || ''])
}

function sameSnapshot(left: SymbolVersion | null, right: SymbolVersion) {
  return left?.instance_id === right?.instance_id
    && left?.data_revision === right?.data_revision
    && left?.result_signature === right?.result_signature
}

export function createSymbolPageModel({ read, verify, pageSize = SYMBOL_PAGE_SIZE, maxPages = 20 }: PageServices) {
  const listeners = new Set<() => void>()
  const requests = new Map<string, { controller: AbortController; promise: Promise<PageOutcome> }>()
  let query = symbolQuery()
  let key: string | null = null
  let queryEpoch = 0
  let snapshotEpoch = 0
  let version: SymbolVersion | null = null
  let newest: SymbolVersion | null = null
  let window: { start: number; end: number; pinnedId: string | null } = { start: 0, end: pageSize, pinnedId: null }
  let snapshot: PageSnapshot = { key, pages: new Map(), total: null, facets: null, facetsCurrent: false,
    error: null, loading: false, snapshotEpoch, version, sidebarTypeCounts: null, sidebarTypeScope: null }

  function publish(next: Partial<PageSnapshot>) {
    snapshot = { ...snapshot, ...next, key, snapshotEpoch, version }
    for (const listen of listeners) listen()
  }

  function cancelRequests() {
    for (const request of requests.values()) request.controller.abort()
    requests.clear()
  }

  function trim(pages: Map<number, SymbolRow[]>) {
    if (pages.size <= maxPages) return pages
    const keep = [...pages.keys()].sort((a, b) => distance(a) - distance(b))
    function distance(offset: number) {
      if (pages.get(offset)!.some(row => row.id === window.pinnedId)) return -1
      if (offset < window.end && offset + pageSize > window.start) return -1
      return Math.abs(offset - window.start)
    }
    return new Map(keep.slice(0, Math.max(maxPages, keep.filter(offset => distance(offset) < 0).length))
      .map(offset => [offset, pages.get(offset)!]))
  }

  function accept(page: RowPage) {
    if (newest?.instance_id === page.instance_id && newest.data_revision > page.data_revision) return false
    newest = { instance_id: page.instance_id, data_revision: page.data_revision }
    const changed = version !== null && !sameSnapshot(version, page)
    if (changed) {
      cancelRequests()
      snapshotEpoch += 1
    }
    version = { ...newest, result_signature: page.result_signature }
    const pages = changed ? new Map<number, SymbolRow[]>() : new Map(snapshot.pages)
    if (page.offset < page.total) pages.set(page.offset, page.items)
    const scope = symbolTypeScope(query)
    const types = page.facets?.workspace_type_counts ??
      (!query.component_library_id ? page.facets?.type_counts : undefined)
    publish({
      sidebarTypeScope: scope,
      sidebarTypeCounts: types ?? (scope === snapshot.sidebarTypeScope ? snapshot.sidebarTypeCounts : null),
      pages: trim(pages),
      total: page.total,
      facets: page.facets ?? snapshot.facets,
      facetsCurrent: Boolean(page.facets) || (!changed && snapshot.facetsCurrent),
      error: null,
      loading: false,
    })
    return true
  }

  function load(offset: number, { facets = false, locateId = '' } = {}) {
    const requestKey = `${offset}:${locateId}:${facets}`
    const existing = requests.get(requestKey)
    if (existing) return existing.promise
    const controller = new AbortController()
    const generation = queryEpoch
    const currentSnapshot = snapshotEpoch
    const request = { ...query, offset, limit: pageSize, include_facets: facets, locate_id: locateId }
    const owns = () => generation === queryEpoch && currentSnapshot === snapshotEpoch
      && !controller.signal.aborted
    const readPage = async (): Promise<PageOutcome> => {
      try {
        const result = await read(request, controller.signal)
        if (!owns()) return { status: 'superseded' }
        const page = parsePage(result, request)
        if (!accept(page)) {
          publish({ loading: false })
          return { status: 'superseded' }
        }
        return { status: 'published', data: page.items, page }
      } catch (error) {
        if (!owns()) return { status: 'superseded' }
        publish({ loading: false, error })
        return { status: 'failed', error }
      } finally {
        if (requests.get(requestKey)?.controller === controller) requests.delete(requestKey)
      }
    }
    const promise = readPage()
    requests.set(requestKey, { controller, promise })
    return promise
  }

  function refresh(nextQuery: Partial<SymbolQuery>, { locateId = '', useViewport = true } = {}) {
    const next = symbolQuery(nextQuery)
    const nextKey = JSON.stringify(next)
    const sameQuery = key === nextKey
    queryEpoch += 1
    cancelRequests()
    query = next
    key = nextKey
    if (!sameQuery) {
      window = { start: 0, end: pageSize, pinnedId: null }
      snapshotEpoch += 1
      version = null
      const scope = symbolTypeScope(query)
      publish({ sidebarTypeCounts: scope === snapshot.sidebarTypeScope ? snapshot.sidebarTypeCounts : null,
        sidebarTypeScope: scope, pages: new Map(), total: null, facets: null, facetsCurrent: false, loading: true, error: null })
    } else {
      publish({ loading: true, error: null })
    }
    const offset = sameQuery && useViewport && !locateId
      ? Math.floor(Math.min(window.start, Math.max(0, (snapshot.total ?? 1) - 1)) / pageSize) * pageSize
      : 0
    return load(offset, { facets: true, locateId })
  }

  function rowAt(index: number) {
    const offset = Math.floor(index / pageSize) * pageSize
    return snapshot.pages.get(offset)?.[index - offset]
  }

  function readLocation(nextQuery: Partial<SymbolQuery>, locateId: string, signal?: AbortSignal) {
    const next = symbolQuery(nextQuery)
    const nextKey = JSON.stringify(next)
    const offset = nextKey === key ? Math.floor(window.start / pageSize) * pageSize : 0
    const request = { ...next, offset, limit: pageSize,
      include_facets: true, locate_id: locateId }
    const generation = queryEpoch
    const epoch = snapshotEpoch
    const hadVersion = version !== null
    return read(request, signal).then(response => {
      const page = parsePage(response, request)
      const commit = () => {
        if (generation !== queryEpoch || signal?.aborted) return false
        if (newest?.instance_id === page.instance_id && newest.data_revision > page.data_revision) return false
        // Signatures are comparable only within the same query. An external file
        // edit can change the visible issue set without advancing data_revision.
        if (version && (epoch !== snapshotEpoch || !hadVersion)) {
          if (version.instance_id !== page.instance_id) return false
          if (nextKey === key && version.data_revision === page.data_revision
              && version.result_signature !== page.result_signature) return false
        }
        if (nextKey !== key) {
          queryEpoch += 1
          snapshotEpoch += 1
          cancelRequests()
          key = nextKey
          query = next
          version = null
          window = { start: page.offset, end: page.offset + pageSize, pinnedId: locateId }
          snapshot = { ...snapshot, pages: new Map(), facets: null, facetsCurrent: false }
        }
        return accept(page)
      }
      return { page, commit }
    })
  }

  function loadWindow(start: number, end: number, pinnedId: string | null = null) {
    window = { start, end, pinnedId }
    const total = snapshot.total
    if (total === null || snapshot.loading) return Promise.resolve([])
    if (total === 0) return snapshot.facetsCurrent ? Promise.resolve([]) : load(0, { facets: true })
    if (start >= end) return Promise.resolve([])
    const reads = []
    let needsFacets = !snapshot.facetsCurrent
    for (let offset = Math.floor(start / pageSize) * pageSize; offset < Math.min(end, total); offset += pageSize) {
      if (needsFacets || !snapshot.pages.has(offset)) {
        reads.push(load(offset, { facets: needsFacets }))
        needsFacets = false
      }
    }
    return Promise.all(reads)
  }

  function snapshotGuard(signal?: AbortSignal) {
    const expected = version
    const generation = queryEpoch
    const epoch = snapshotEpoch
    if (!expected) throw new Error('Missing symbol snapshot')
    return (result: SymbolVersion) => {
      if (signal?.aborted || generation !== queryEpoch || epoch !== snapshotEpoch
          || !sameSnapshot(expected, result)) {
        throw new Error('Symbol snapshot changed')
      }
    }
  }

  async function readRange(first: number, last: number, signal?: AbortSignal) {
    const check = snapshotGuard(signal)
    const present = []
    for (let index = first; index <= last; index += 1) {
      const row = rowAt(index)
      if (!row) break
      present.push(row.id)
    }
    if (present.length === last - first + 1) return present
    const selectedIds = []
    for (let offset = first; offset <= last; offset += MAX_IDS_PER_REQUEST) {
      const request = { ...query, offset, limit: Math.min(MAX_IDS_PER_REQUEST, last - offset + 1), fields: 'ids' as const }
      const page = parsePage(await read(request, signal), request)
      check(page)
      if (page.offset !== offset || page.ids.length !== request.limit) throw new Error('Incomplete symbol range')
      selectedIds.push(...page.ids)
    }
    return selectedIds
  }

  async function verifySelection(ids: string[], anchorId?: string | null, signal?: AbortSignal) {
    const check = snapshotGuard(signal)
    const matched = new Set<string>()
    const locked = new Set<string>()
    let anchorIndex = null
    for (let start = 0; start < Math.max(1, ids.length); start += MAX_IDS_PER_REQUEST) {
      const result = parseVerification(await verify({ query, ids: ids.slice(start, start + MAX_IDS_PER_REQUEST),
        ...(anchorId && start === 0 ? { anchor_id: anchorId } : {}) }, signal))
      check(result)
      if (!Array.isArray(result.matched_ids)) throw new Error('Invalid selection verification')
      for (const id of result.matched_ids) matched.add(id)
      for (const id of result.locked_ids || []) locked.add(id)
      if (start === 0 && result.anchor_index !== null) {
        if (!Number.isSafeInteger(result.anchor_index) || result.anchor_index < 0)
          throw new Error('Invalid symbol anchor')
        anchorIndex = result.anchor_index
      }
    }
    return { matched, locked, anchorIndex }
  }

  return {
    getSnapshot: () => snapshot,
    subscribe(listener: () => void) {
      listeners.add(listener)
      return () => listeners.delete(listener)
    },
    refresh, loadWindow, rowAt, readRange, verifySelection, readLocation,
    ensure(nextQuery: Partial<SymbolQuery>) {
      if (key !== JSON.stringify(symbolQuery(nextQuery))) return refresh(nextQuery)
    },
    invalidate() {
      queryEpoch += 1
      cancelRequests()
      key = null
      publish({ loading: false })
    },
  }
}
