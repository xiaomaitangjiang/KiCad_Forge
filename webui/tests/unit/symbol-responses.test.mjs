import assert from 'node:assert/strict'
import test from 'node:test'
import { parsePage, parseRow, parseVerification } from '../../src/models/symbol-response.ts'

const request = { offset: 0, limit: 1, include_facets: true }
const page = { items: [{ id: 'a', name: 'Part', locked: false }], offset: 0, limit: 1, total: 1,
  located_index: 0, instance_id: 'host', data_revision: 0, facets: { workspace_total: 1, type_counts: [] } }

test('symbol reads preserve UUIDs, real zeroes and optional display fields', () => {
  assert.deepEqual(parsePage(page, request), page)
  assert.equal(parseRow(page.items[0]), page.items[0])
  const verification = { ...page, matched_ids: [], locked_ids: [], anchor_index: null }
  assert.equal(parseVerification(verification), verification)
})

test('malformed rows, counts, IDs and revisions fail at the read boundary', () => {
  for (const row of [null, {}, { id: 9 }, { id: 'a', locked: 1 }, { id: 'a', name: {} }]) {
    assert.throws(() => parseRow(row))
    assert.throws(() => parsePage({ ...page, items: [row] }, request))
  }
  assert.throws(() => parsePage({ ...page, facets: { workspace_total: -1 } }, request))
  assert.throws(() => parsePage({ ...page, ids: [null] }, { ...request, fields: 'ids' }))
  assert.throws(() => parsePage({ ...page, data_revision: '1' }, request))
  assert.throws(() => parseVerification({ ...page, matched_ids: [42], anchor_index: null }))
})
