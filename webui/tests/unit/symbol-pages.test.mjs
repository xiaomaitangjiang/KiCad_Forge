import assert from 'node:assert/strict'
import test from 'node:test'

import { createSymbolPageModel } from '../../src/models/symbol-pages.ts'
import { parsePage, parseRow, parseVerification } from '../../src/models/symbol-response.ts'

function deferred() {
  let resolve
  const promise = new Promise(done => { resolve = done })
  return { promise, resolve }
}

function page({ offset = 0, limit = 2, fields, include_facets }, {
  total = 10, name = 'A', revision = 1, signature,
} = {}) {
  const ids = Array.from({ length: Math.min(limit, Math.max(0, total - offset)) },
    (_, index) => name + (offset + index))
  return {
    ...fields === 'ids' ? { ids } : { items: ids.map(id => ({ id })) },
    total, limit, offset, instance_id: 'instance', data_revision: revision,
    located_index: null, result_signature: signature,
    facets: include_facets ? { workspace_total: total, type_counts: [] } : undefined,
  }
}

test('a distant viewport loads its page without loading intervening pages', async () => {
  const offsets = []
  const model = createSymbolPageModel({
    pageSize: 2, maxPages: 2,
    read: async request => { offsets.push(request.offset); return page(request) },
  })
  await model.refresh({})
  assert.equal(model.getSnapshot().total, 10)
  assert.equal(model.rowAt(8), undefined)
  await model.loadWindow(8, 10)
  assert.deepEqual(offsets, [0, 8])
  assert.equal(model.rowAt(8).id, 'A8')
  await model.loadWindow(4, 6, 'A0')
  assert.equal(model.rowAt(0).id, 'A0')
  assert.equal(model.rowAt(8), undefined)
})

test('A to B to A rejects the first A response even at the same data version', async () => {
  const requests = []
  const model = createSymbolPageModel({ pageSize: 2, read: request => {
    const pending = deferred()
    requests.push({ ...pending, request })
    return pending.promise
  } })
  const first = model.refresh({ q: 'A' })
  const second = model.refresh({ q: 'B' })
  const third = model.refresh({ q: 'A' })
  requests[2].resolve(page(requests[2].request, { name: 'latest' }))
  await third
  requests[0].resolve(page(requests[0].request, { name: 'old' }))
  requests[1].resolve(page(requests[1].request, { name: 'also old' }))
  await Promise.all([first, second])
  assert.equal(model.rowAt(0).id, 'latest0')
})

test('a range across missing pages returns ordered IDs or rejects as a whole', async () => {
  let signature = 'original'
  const fields = []
  const model = createSymbolPageModel({ pageSize: 2, read: async request => {
    fields.push(request.fields)
    return page(request, { signature })
  } })
  await model.refresh({ issue_only: true })
  assert.deepEqual(await model.readRange(1, 7), ['A1', 'A2', 'A3', 'A4', 'A5', 'A6', 'A7'])
  assert.deepEqual(fields, [undefined, 'ids'])
  signature = 'changed'
  await assert.rejects(model.readRange(0, 7))
})

test('a page with a new issue signature invalidates other in-flight pages', async () => {
  const pending = new Map()
  const model = createSymbolPageModel({ pageSize: 2, read: request => {
    if (request.offset === 0) return Promise.resolve(page(request, { signature: 'original' }))
    const wait = deferred()
    pending.set(request.offset, { request, ...wait })
    return wait.promise
  } })
  await model.refresh({ issue_only: true })
  const loading = model.loadWindow(4, 8)
  const latest = pending.get(4)
  latest.resolve(page(latest.request, { signature: 'latest', name: 'new' }))
  await latest.promise
  const late = pending.get(6)
  late.resolve(page(late.request, { signature: 'original', name: 'old' }))
  await loading
  assert.equal(model.rowAt(4).id, 'new4')
  assert.equal(model.rowAt(0), undefined)
  assert.equal(model.rowAt(6), undefined)
})

test('an edit location cannot restore an old issue signature at the same database revision', async () => {
  const locate = deferred()
  const query = { issue_only: true }
  let signature = 'before-file-change'
  const model = createSymbolPageModel({ pageSize: 2, read: async request => {
    const response = page(request, { signature })
    if (request.locate_id) await locate.promise
    return response
  } })
  await model.refresh(query)
  const late = model.readLocation(query, 'A0')
  signature = 'after-file-change'
  await model.loadWindow(4, 6)
  locate.resolve()

  assert.equal((await late).commit(), false)
  assert.equal(model.getSnapshot().version.result_signature, signature)
  assert.equal(model.rowAt(4).id, 'A4')
})

test('an older database revision cannot replace the current results', async () => {
  let revision = 4
  const model = createSymbolPageModel({ pageSize: 2,
    read: async request => page(request, { revision, name: String(revision) }),
  })
  await model.refresh({})
  revision = 3
  assert.equal((await model.refresh({})).status, 'superseded')
  assert.equal(model.rowAt(0).id, '40')
})

test('sidebar counts stay visible across row filters and are isolated by library scope', async () => {
  const requests = []
  const model = createSymbolPageModel({ pageSize: 2, read: request => {
    const pending = deferred()
    requests.push({ ...pending, request })
    return pending.promise
  } })
  function reply(i, id) {
    const { request, resolve } = requests[i]
    const result = page(request, { signature: request.issue_only ? 'issues' : undefined })
    result.facets.workspace_type_counts = [{ type_id: id, count: 1 }]
    resolve(result)
  }
  const first = model.refresh({ component_library_id: 'a', library: 'child-a' })
  reply(0, 'Resistor')
  await first
  const type = model.refresh({ component_library_id: 'a', library: 'child-a', type_id: 'Resistor' })
  assert.deepEqual(model.getSnapshot().sidebarTypeCounts, [{ type_id: 'Resistor', count: 1 }])
  const other = model.refresh({ component_library_id: 'b', library: 'child-b' })
  assert.equal(model.getSnapshot().sidebarTypeCounts, null)
  const back = model.refresh({ component_library_id: 'a', library: 'child-a', issue_only: true })
  reply(3, 'Capacitor')
  await back
  reply(1, 'Old')
  reply(2, 'Other')
  await Promise.all([type, other])
  assert.deepEqual(model.getSnapshot().sidebarTypeCounts, [{ type_id: 'Capacitor', count: 1 }])
})

test('symbol reads preserve UUIDs, real zeroes, power/exempt booleans and optional display fields', () => {
  const request = { offset: 0, limit: 1, include_facets: true }
  const samplePage = {
    items: [{ id: 'a', name: 'Part', locked: false, is_power: true, footprint_exempt: true }],
    offset: 0, limit: 1, total: 1,
    located_index: 0, instance_id: 'host', data_revision: 0,
    facets: { workspace_total: 1, type_counts: [] },
  }
  assert.deepEqual(parsePage(samplePage, request), samplePage)
  assert.equal(parseRow(samplePage.items[0]), samplePage.items[0])
  const verification = { ...samplePage, matched_ids: [], locked_ids: [], anchor_index: null }
  assert.equal(parseVerification(verification), verification)
})

test('malformed rows, counts, IDs, booleans and revisions fail at the read boundary', () => {
  const request = { offset: 0, limit: 1, include_facets: true }
  const samplePage = {
    items: [{ id: 'a', name: 'Part', locked: false }],
    offset: 0, limit: 1, total: 1,
    located_index: 0, instance_id: 'host', data_revision: 0,
    facets: { workspace_total: 1, type_counts: [] },
  }
  for (const row of [
    null, {}, { id: 9 }, { id: 'a', locked: 1 }, { id: 'a', name: {} },
    { id: 'pwr-2', is_power: 'yes' }, { id: 'pwr-3', footprint_exempt: 1 },
  ]) {
    assert.throws(() => parseRow(row))
    assert.throws(() => parsePage({ ...samplePage, items: [row] }, request))
  }
  assert.throws(() => parsePage({ ...samplePage, facets: { workspace_total: -1 } }, request))
  assert.throws(() => parsePage({ ...samplePage, ids: [null] }, { ...request, fields: 'ids' }))
  assert.throws(() => parsePage({ ...samplePage, data_revision: '1' }, request))
  assert.throws(() => parseVerification({ ...samplePage, matched_ids: [42], anchor_index: null }))
})
