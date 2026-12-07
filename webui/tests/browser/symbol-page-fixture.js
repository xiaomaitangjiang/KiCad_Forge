import { isProblemSymbol } from '../../src/lib/footprintStatus.ts'

const typeOf = row => row.type_id || row.type || ''
const inLibrary = (row, library) => !library || row.library_id === library

export function symbolPageResponse(payload, url, revision) {
  if (url.pathname !== '/api/symbols' || url.searchParams.get('format') !== 'page' || !Array.isArray(payload)) {
    return payload
  }
  const p = url.searchParams
  const visible = payload.filter(row => inLibrary(row, p.get('library')))
  const workspace = p.get('component_library_id')
  const scoped = visible.filter(row => !workspace || row.component_library_id === workspace)
  const type = p.get('type_id')
  const issue = p.get('issue_only') === 'true'
  const found = scoped.filter(row => (!type || typeOf(row) === type) && (!issue || isProblemSymbol(row)))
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
    ...(issue ? { result_signature: JSON.stringify(found.map(row => row.id)) } : {}),
    facets: { workspace_total: scoped.length,
      workspace_type_counts: [...scopedCounts].map(([type_id, count]) => ({ type_id, count })),
      type_counts: [...counts].map(([type_id, count]) => ({ type_id, count })) },
  }
}
