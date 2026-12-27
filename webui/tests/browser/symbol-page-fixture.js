import { footprintStatusOf, isProblemSymbol, modelStatusOf } from '../../src/lib/footprintStatus.ts'

const typeOf = row => row.type_id || row.type || ''
const isUnclassified = row => !typeOf(row) || typeOf(row) === 'Unknown'
const inLibrary = (row, library) => !library || row.library_id === library

function matchesKeyword(row, q) {
  if (!q) return true
  const needle = String(q).toLowerCase()
  return [row.name, row.description, row.mpn].some(value =>
    typeof value === 'string' && value.toLowerCase().includes(needle))
}

function matchesType(row, type) {
  if (!type) return true
  if (type === 'Unknown') return isUnclassified(row)
  return typeOf(row) === type
}

function matchesIssueFilter(row, issueFilter) {
  if (!issueFilter) return true
  const fp = footprintStatusOf(row)
  const model = modelStatusOf(row)
  const exempt = row.footprint_exempt === true
  const fpProblem = !exempt && fp !== 'available' && fp !== 'unknown'
  const modelProblem = !exempt && fp === 'available' && model !== 'available' && model !== 'unknown'
  const anyProblem = isProblemSymbol(row) && !exempt
  if (issueFilter === 'any') return anyProblem
  if (issueFilter === 'ok') return !anyProblem
  if (issueFilter === 'footprint_any') return fpProblem
  if (issueFilter === 'model_any') return modelProblem
  if (issueFilter.startsWith('footprint_')) {
    return !exempt && fp === issueFilter.slice('footprint_'.length)
  }
  if (issueFilter.startsWith('model_')) {
    return !exempt && fp === 'available' && model === issueFilter.slice('model_'.length)
  }
  return true
}

function filterRows(payload, query) {
  const q = query.q || ''
  const library = query.library || ''
  const workspace = query.component_library_id || ''
  const type = query.type_id || ''
  const issueFilter = query.issue_type || (query.issue_only ? 'any' : '')
  const visible = payload.filter(row => matchesKeyword(row, q) && inLibrary(row, library))
  const scoped = visible.filter(row => !workspace || row.component_library_id === workspace)
  const found = scoped.filter(row => matchesType(row, type) && matchesIssueFilter(row, issueFilter))
  return { visible, scoped, found, issueFilter }
}

export function verifySelectionResponse(payload, body, revision) {
  const query = body?.query || {}
  const { found, issueFilter } = filterRows(Array.isArray(payload) ? payload : [], query)
  const ids = Array.isArray(body?.ids) ? body.ids : []
  const matched = found.filter(row => ids.includes(row.id))
  const anchorIndex = body?.anchor_id ? found.findIndex(row => row.id === body.anchor_id) : -1
  return {
    matched_ids: matched.map(row => row.id),
    locked_ids: matched.filter(row => row.locked === true).map(row => row.id),
    anchor_index: anchorIndex < 0 ? null : anchorIndex,
    instance_id: 'fixture',
    data_revision: revision,
    ...(issueFilter ? { result_signature: JSON.stringify(found.map(row => row.id)) } : {}),
  }
}

export function symbolPageResponse(payload, url, revision) {
  if (url.pathname !== '/api/symbols' || url.searchParams.get('format') !== 'page' || !Array.isArray(payload)) {
    return payload
  }
  const p = url.searchParams
  const { visible, scoped, found, issueFilter } = filterRows(payload, {
    q: p.get('q') || '',
    library: p.get('library') || '',
    component_library_id: p.get('component_library_id') || '',
    type_id: p.get('type_id') || '',
    issue_type: p.get('issue_type') || '',
    issue_only: p.get('issue_only') === 'true',
  })
  const limit = Number(p.get('limit')) || 100
  const located = found.findIndex(row => row.id === p.get('locate_id'))
  const offset = located < 0 ? Number(p.get('offset') || 0) : Math.floor(located / limit) * limit
  const items = found.slice(offset, offset + limit)
  const counts = new Map()
  for (const row of visible) counts.set(typeOf(row), 1 + (counts.get(typeOf(row)) || 0))
  const scopedCounts = new Map()
  for (const row of scoped) scopedCounts.set(typeOf(row), (scopedCounts.get(typeOf(row)) || 0) + 1)
  return {
    ...p.get('fields') === 'ids' ? { ids: items.map(row => row.id) } : { items },
    total: found.length, limit, offset, located_index: located === -1 ? null : located,
    instance_id: 'fixture', data_revision: revision,
    ...(issueFilter ? { result_signature: JSON.stringify(found.map(row => row.id)) } : {}),
    facets: { workspace_total: scoped.length,
      workspace_type_counts: [...scopedCounts].map(([type_id, count]) => ({ type_id, count })),
      type_counts: [...counts].map(([type_id, count]) => ({ type_id, count })) },
  }
}
