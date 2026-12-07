import test from 'node:test'
import assert from 'node:assert/strict'
import { createMatchingRefresh } from '../../src/models/matching-refresh.ts'

const published = { status: 'published' }

function fixture(overrides = {}) {
  return createMatchingRefresh({
    queryKey: () => 'A', status: () => ({}),
    symbols: async () => published, libraries: async () => published,
    readStatus: async () => published, begin: () => true, end() {}, ...overrides,
  })
}

test('host change rereads symbols and libraries before confirming the receipt', async () => {
  const calls = []
  const flow = fixture({
    status: () => ({ version: { instance_id: 'old', data_revision: 1 } }),
    symbols: async () => { calls.push('symbols'); return published },
    libraries: async () => { calls.push('libraries'); return published },
    readStatus: async () => ({ ...published, version: { instance_id: 'new', data_revision: 1 } }),
  })
  const result = await flow.refreshMatchingViews({ instance_id: 'old', data_revision: 2 }, null)
  assert.equal(result.status, 'published')
  assert.deepEqual(calls, ['symbols', 'libraries', 'symbols', 'libraries'])
})

test('busy reads retry and a newer query discards an in-flight refresh', async () => {
  let calls = 0, key = 'A'
  const flow = fixture({ queryKey: () => key, symbols: async () => {
    if (++calls === 1) return { status: 'failed', reason: 'busy' }
    return published
  } })
  assert.equal((await flow.refreshMatchingViews(null, null)).status, 'published')
  assert.equal(calls, 2)
  const pending = flow.refreshMatchingViews(null, null)
  key = 'B'
  assert.equal((await pending).discarded, true)
})

test('watcher follows the shared write gate and resumes with the confirmed version', async () => {
  const version = { instance_id: 'host', data_revision: 2 }
  let allowed = false
  const calls = []
  const flow = fixture({ begin: () => allowed, end: () => calls.push('end'),
    readStatus: async () => ({ ...published, version }) })
  const detach = flow.attachWatch({ pause: () => calls.push('pause'), resume: receipt => calls.push(receipt) })
  assert.equal(flow.beginMatchingWrite(), false)
  assert.deepEqual(calls, [])
  allowed = true
  assert.ok(flow.beginMatchingWrite())
  assert.equal(flow.canRead(), false)
  await flow.refreshMatchingViews(version, null)
  flow.endMatchingWrite()
  assert.equal(flow.canRead(), true)
  assert.deepEqual(calls, ['pause', 'end', version])
  detach()
  flow.beginMatchingWrite()
  assert.deepEqual(calls, ['pause', 'end', version])
})
