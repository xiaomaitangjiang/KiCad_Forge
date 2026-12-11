import assert from 'node:assert/strict'
import test from 'node:test'
import { createSymbolBrowser } from '../../src/models/symbol-browser.ts'

function setup(total = 2, pageSize = 200) {
  const reads = [], details = [], intents = []
  const model = createSymbolBrowser({
    pageSize,
    read(request) {
      return new Promise(resolve => reads.push(() => resolve({
        items: Array.from({ length: Math.min(request.limit, total - request.offset) }, (_, i) => ({
          id: request.component_library_id + (i + request.offset), name: 'same',
        })), total, limit: request.limit, offset: request.offset, located_index: null,
        instance_id: 'host', data_revision: 1, facets: { workspace_total: total, type_counts: [] },
      })))
    },
    verify: async ({ ids }) => ({ matched_ids: ids, locked_ids: [], anchor_index: null,
      instance_id: 'host', data_revision: 1 }),
    detail: id => new Promise(resolve => details.push(() => resolve({ id, name: 'old' }))),
    onIntent: kind => intents.push(kind), onError: assert.fail,
  })
  return { model, reads, details, intents }
}

test('workspace A → B → A rejects late pages and off-page details including same-name rows', async () => {
  const { model, reads, details } = setup()
  const switchTo = workspace => {
    model.setQuery({ component_library_id: workspace })
    return model.refresh()
  }
  const first = switchTo('A'), second = switchTo('B'), third = switchTo('A')
  reads[2](); await third
  model.select(model.pages.rowAt(1), { index: 1 })
  assert.equal(model.getSnapshot().selected.id, 'A1')
  reads[0](); reads[1](); await Promise.all([first, second])
  assert.equal(model.getSnapshot().selected.id, 'A1')
  model.replaceSelection({ ids: ['distant'], anchorId: 'distant', activeId: 'distant' })
  const latest = switchTo('B')
  details[0](); reads[3](); await latest
  assert.equal(model.getSnapshot().selected, null)
  assert.deepEqual(model.getSnapshot().selection.ids, [])
})

test('selection is synchronous and separate from a silent post-commit query change', async () => {
  const { model, reads, intents } = setup()
  const read = model.refresh()
  reads[0](); await read
  model.select(model.pages.rowAt(0), { index: 0 })
  model.select(model.pages.rowAt(1), { index: 1, mode: 'toggle' })
  assert.deepEqual(model.getSnapshot().selection.ids, ['0', '1'])
  model.setQuery({ q: 'x' }, { silent: true })
  assert.deepEqual(model.getSnapshot().selection.ids, ['0', '1'])
  assert.deepEqual(intents, ['selection', 'selection'])
  model.setQuery({ type_id: 'resistor' })
  assert.deepEqual(model.getSnapshot().selection.ids, [])
})

for (const [total, pageSize, expected] of [[0, 200, 0], [1, 200, 1], [200, 200, 200], [201, 200, 0], [2, 1, 0]]) {
  test(`ED-021 selects ${expected} with total=${total}, pageSize=${pageSize}`, async () => {
    const { model, reads } = setup(total, pageSize)
    const read = model.refresh()
    reads[0](); await read
    model.selectAll()
    assert.equal(model.getSnapshot().selection.ids.length, expected)
    const snapshot = model.getSnapshot()
    assert.equal(model.getSnapshot(), snapshot)
  })
}

test('a pending locate cannot commit after two synchronous filter actions before React renders', async () => {
  const { model, reads } = setup()
  const first = model.refresh()
  reads[0](); await first
  const locate = model.pages.readLocation(model.getSnapshot().query, '0')
  model.setQuery({ q: 'B' })
  model.setQuery({ q: '' })
  reads[1]()
  assert.equal((await locate).commit(), false)
  assert.equal(model.getSnapshot().shown, false)
})

function locationFixture({ version = {}, fail = '', matched = ['a', 'b'] } = {}) {
  const requests = []
  const snapshot = { instance_id: 'host', data_revision: 2, result_signature: 'signature' }
  const model = createSymbolBrowser({
    pageSize: 1, onIntent() {}, onError: assert.fail, detail: assert.fail,
    async read(request) {
      requests.push(request)
      if (fail === 'read') throw new Error(fail)
      return { ...snapshot, items: [{ id: 'a' }], limit: 1, offset: 0, total: 2,
        located_index: 0, facets: { workspace_total: 2, type_counts: [] } }
    },
    async verify(request) {
      requests.push(request)
      if (fail === 'verify') throw new Error(fail)
      return { ...snapshot, ...version, matched_ids: matched, anchor_index: null }
    },
  })
  return { model, requests }
}

test('post-edit locate verifies off-page IDs against the destination query before publishing', async () => {
  const { model, requests } = locationFixture()
  const query = { ...model.getSnapshot().query, library: 'destination' }
  const ids = ['a', 'missing', 'b']
  const result = await model.readRefreshLocation(query, ids)
  assert.equal(result.status, 'published')
  assert.equal(requests[0].locate_id, 'a')
  assert.deepEqual(requests[1], { query, ids })
  assert.deepEqual(result.selection, { selected: ['a', 'b'], missing: ['missing'] })
  assert.deepEqual(result.location, { id: 'a', index: 0 })
  assert.equal(model.pages.rowAt(0), undefined)
  assert.equal(result.commit(), true)
  assert.equal(model.pages.rowAt(0).id, 'a')
})

for (const version of [{ instance_id: 'other' }, { data_revision: 3 }, { result_signature: 'new' }]) {
  test('post-edit locate discards conflicting ' + Object.keys(version)[0], async () => {
    const { model } = locationFixture({ version })
    assert.deepEqual(await model.readRefreshLocation(model.getSnapshot().query, ['a', 'b']), { status: 'superseded' })
    assert.equal(model.pages.rowAt(0), undefined)
  })
}

for (const fail of ['read', 'verify']) {
  test('post-edit locate preserves the previous page on ' + fail + ' failure', async () => {
    const { model } = locationFixture({ fail })
    const result = await model.readRefreshLocation(model.getSnapshot().query, ['a', 'b'])
    assert.equal(result.status, 'failed')
    assert.equal(result.error.message, fail)
    assert.equal(model.pages.rowAt(0), undefined)
  })
}

test('in-page locate skips verification and a later query invalidates its commit', async () => {
  const { model, requests } = locationFixture()
  const result = await model.readRefreshLocation(model.getSnapshot().query, ['a'])
  assert.equal(requests.length, 1)
  model.setQuery({ q: 'changed' })
  assert.equal(result.commit(), false)
})

test('issue_type and sort changes clear selection while showAll keeps keyword and sort', async () => {
  const { model, reads } = setup()
  const init = model.refresh()
  reads[0](); await init
  model.select(model.pages.rowAt(0), { index: 0 })
  assert.deepEqual(model.getSnapshot().selection.ids, ['0'])

  model.setQuery({ issue_type: 'model_unassigned' })
  assert.equal(model.getSnapshot().query.issue_type, 'model_unassigned')
  assert.equal(model.getSnapshot().query.issue_only, false)
  assert.deepEqual(model.getSnapshot().selection.ids, [])

  model.setQuery({ q: 'LM358', sort_by: 'pins', sort_dir: 'desc', library: 'lib-1', type_id: 'IC' })
  assert.equal(model.getSnapshot().query.sort_by, 'pins')
  assert.equal(model.getSnapshot().query.sort_dir, 'desc')

  const all = model.showAll()
  reads[1](); await all
  assert.equal(model.getSnapshot().query.q, 'LM358')
  assert.equal(model.getSnapshot().query.sort_by, 'pins')
  assert.equal(model.getSnapshot().query.sort_dir, 'desc')
  assert.equal(model.getSnapshot().query.library, '')
  assert.equal(model.getSnapshot().query.type_id, '')
  assert.equal(model.getSnapshot().query.issue_type, '')
  assert.equal(model.getSnapshot().query.issue_only, false)
})

test('switchWorkspaceQuery resets synchronously and refreshes with the latest query after save', async () => {
  const { createSymbolRefresher, switchWorkspaceQuery } = await import('../../src/models/symbol-browser.ts')
  const events = []
  const query = { search: 'q1', targetLib: 'lib1' }
  const load = (search, lib) => { events.push(['load', search, lib]); return Promise.resolve() }
  const refresh = createSymbolRefresher(load, () => query)
  let release
  const save = () => new Promise(resolve => { release = resolve })
  const switching = switchWorkspaceQuery({
    resetQuery: (search, lib) => {
      query.search = search
      query.targetLib = lib
      events.push(['reset', search, lib])
    },
    loadFresh: (search, lib) => load(search, lib),
    save,
    refresh,
  })
  assert.deepEqual(events[0], ['reset', '', ''])
  await new Promise(resolve => setImmediate(resolve))
  query.search = 'q2'
  query.targetLib = 'lib2'
  release()
  await switching
  assert.deepEqual(events.filter(e => e[0] === 'load').map(e => [e[1], e[2]]), [['', ''], ['q2', 'lib2']])
})
