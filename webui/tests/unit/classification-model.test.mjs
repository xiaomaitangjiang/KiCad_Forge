import test from 'node:test'
import assert from 'node:assert/strict'
import { createClassificationModel } from '../../src/models/classification.ts'
import { createMatchingRefresh } from '../../src/models/matching-refresh.ts'

function deferred() {
  let resolve
  let reject
  const promise = new Promise((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

function makeReport(extra = {}) {
  return {
    ok: true,
    summary: {
      total: 5,
      revision: 3,
      protected_count: 2,
      matched: 2,
      unmatched: 1,
      conflicts: 0,
      input_too_long: 0,
      evaluation_limited: 0,
      evaluation_errors: 0,
      would_update: 2,
      unchanged: 0,
      type_updated: 2,
      source_changed: 0,
      cas_skipped: 0,
      deleted: 0,
      rolled_back: 0,
      not_attempted: 0,
    },
    details: [
      {
        symbol_id: 'sym-1',
        library_id: 'lib-a',
        component_library_id: 'pkg-a',
        name: 'R1',
        status: 'matched',
        reason: 'matched rule',
        structured_evidence: [],
        write_status: 'updated',
        write_reason: 'updated',
      },
    ],
    instance_id: 'host-1',
    data_revision: 12,
    ...extra,
  }
}

function createHarness(overrides = {}) {
  const notifications = []
  let writesBegan = 0
  let writesEnded = 0
  let resets = 0
  const calls = { classify: [], refresh: [] }

  const model = createClassificationModel({
    classify: async (scope) => {
      calls.classify.push(scope)
      return makeReport()
    },
    refreshMatchingViews: async (report, previous, restart) => {
      calls.refresh.push({ report, previous, restart })
      return { status: 'published', details: [] }
    },
    beginMatchingWrite: () => {
      writesBegan += 1
      return true
    },
    endMatchingWrite: () => {
      writesEnded += 1
    },
    notify: (msg) => notifications.push(msg),
    resetScope: () => {
      resets += 1
    },
    messages: {
      scopeUnavailable: () => 'scope-unavailable',
      classifying: (label) => `classifying:${label}`,
      failed: (err) => `failed:${err}`,
      failedUnknown: () => 'unknown',
      invalidResponse: () => 'invalid-response',
      resultUnknown: (err) => `result-unknown:${err}`,
    },
    ...overrides,
  })

  return {
    model,
    notifications,
    calls,
    get writesBegan() { return writesBegan },
    get writesEnded() { return writesEnded },
    get resets() { return resets },
  }
}

test('createClassificationModel freezes scopeParams and tracks busy/canClose across write and refresh', async () => {
  const writeGate = deferred()
  const refreshGate = deferred()
  const h = createHarness({
    classify: (scope) => {
      h.calls.classify.push(scope)
      return writeGate.promise
    },
    refreshMatchingViews: (report, previous, restart) => {
      h.calls.refresh.push({ report, previous, restart })
      return refreshGate.promise
    },
  })

  h.model.openScope()
  assert.equal(h.model.getSnapshot().scopeOpen, true)
  assert.equal(h.model.getSnapshot().busy, false)
  assert.equal(h.model.getSnapshot().canClose, true)

  const mutableParams = { library_id: 'lib-b' }
  const runPromise = h.model.run({ key: 'library:lib-b', label: 'Pkg B / Lib B', params: mutableParams })
  mutableParams.library_id = 'mutated'

  assert.equal(h.model.getSnapshot().scopeOpen, false)
  assert.equal(h.model.getSnapshot().busy, true)
  assert.equal(h.model.getSnapshot().canClose, false)
  assert.equal(h.model.closeResult(), false)
  assert.deepEqual(h.calls.classify, [{ library_id: 'lib-b' }])

  writeGate.resolve(makeReport())
  await Promise.resolve()
  await Promise.resolve()

  assert.equal(h.model.getSnapshot().busy, true)
  assert.equal(h.model.getSnapshot().canClose, false)
  assert.equal(h.model.getSnapshot().refresh?.status, 'pending')
  assert.deepEqual(h.model.getSnapshot().result?.scopeParams, { library_id: 'lib-b' })
  assert.equal(h.model.getSnapshot().result?.scopeKey, 'library:lib-b')
  assert.equal(h.model.getSnapshot().result?.scopeLabel, 'Pkg B / Lib B')
  assert.equal(h.model.closeResult(), false)

  refreshGate.resolve({ status: 'published', details: [] })
  await runPromise

  assert.equal(h.model.getSnapshot().busy, false)
  assert.equal(h.model.getSnapshot().canClose, true)
  assert.equal(h.model.getSnapshot().awaitingRefresh, false)
  assert.equal(h.writesBegan, 1)
  assert.equal(h.writesEnded, 1)
  assert.equal(h.model.closeResult(), true)
  assert.equal(h.model.getSnapshot().result, null)
})

test('failed refresh keeps awaitingRefresh, reopens report on openScope, and reconciles via status / host change', async () => {
  let refreshCount = 0
  const h = createHarness({
    refreshMatchingViews: async (report, previous, restart) => {
      refreshCount += 1
      h.calls.refresh.push({ report, previous, restart })
      if (refreshCount === 1) {
        return {
          status: 'failed',
          details: [{ source: 'classifying.sources.status', status: 'failed', error: 'busy' }],
        }
      }
      return { status: 'published', details: [] }
    },
  })

  await h.model.run({ key: 'package:pkg-a', label: 'Pkg A', params: { component_library_id: 'pkg-a' } })
  assert.equal(h.model.getSnapshot().awaitingRefresh, true)
  assert.equal(h.model.getSnapshot().canClose, true)

  // Closing and clicking auto-classify again reopens the pending report instead of scope modal.
  assert.equal(h.model.closeResult(), true)
  assert.equal(h.model.getSnapshot().result, null)
  h.model.openScope()
  assert.equal(h.model.getSnapshot().scopeOpen, false)
  assert.equal(h.model.getSnapshot().result?.scopeKey, 'package:pkg-a')

  // Stale revision does not confirm receipt.
  h.model.reconcileStatus({ known: true, version: { instance_id: 'host-1', data_revision: 11 } })
  assert.equal(h.model.getSnapshot().awaitingRefresh, true)

  // Matching host + revision >= receipt confirms status refresh.
  h.model.reconcileStatus({ known: true, version: { instance_id: 'host-1', data_revision: 12 } })
  assert.equal(h.model.getSnapshot().awaitingRefresh, false)
  assert.equal(h.model.getSnapshot().refresh?.status, 'published')

  // Host restart triggers a fresh restart refresh when awaitingRefresh is true.
  const h2 = createHarness({
    refreshMatchingViews: async (report, previous, restart) => {
      h2.calls.refresh.push({ report, previous, restart })
      return restart
        ? { status: 'published', details: [] }
        : { status: 'failed', details: [{ source: 'classifying.sources.libraries', status: 'failed', error: 'err' }] }
    },
  })
  await h2.model.run({ key: 'all', label: 'All', params: {} })
  assert.equal(h2.model.getSnapshot().awaitingRefresh, true)
  h2.model.reconcileStatus({ known: true, version: { instance_id: 'host-2', data_revision: 1 } })
  await new Promise(resolve => setTimeout(resolve, 0))
  assert.equal(h2.calls.refresh.at(-1)?.restart, true)
  assert.equal(h2.model.getSnapshot().awaitingRefresh, false)
})

test('run rejects unavailable scope, handles plain error without report, and keeps partial report from HTTP error payload', async () => {
  const h1 = createHarness()
  await h1.model.run(undefined)
  assert.deepEqual(h1.notifications, ['scope-unavailable'])
  assert.equal(h1.writesBegan, 0)

  const h2 = createHarness({
    classify: async () => ({ ok: false, error: 'config unhealthy' }),
  })
  await h2.model.run({ key: 'all', label: 'All', params: {} })
  assert.deepEqual(h2.notifications, ['classifying:All', 'failed:config unhealthy'])
  assert.equal(h2.model.getSnapshot().result, null)
  assert.equal(h2.writesEnded, 1)

  const partial = makeReport({ ok: false, error: 'batch 2 failed' })
  const h3 = createHarness({
    classify: async () => {
      throw { kind: 'http', status: 500, payload: partial }
    },
  })
  await h3.model.run({ key: 'all', label: 'All', params: {} })
  assert.equal(h3.model.getSnapshot().result?.error, 'batch 2 failed')
  assert.equal(h3.model.getSnapshot().result?.summary.type_updated, 2)
  assert.equal(h3.calls.refresh.length, 1)
})

// ---------- Matching Refresh ----------

const publishedRefresh = { status: 'published' }

function refreshFixture(overrides = {}) {
  return createMatchingRefresh({
    queryKey: () => 'A', status: () => ({}),
    symbols: async () => publishedRefresh, libraries: async () => publishedRefresh,
    readStatus: async () => publishedRefresh, begin: () => true, end() {}, ...overrides,
  })
}

test('host change rereads symbols and libraries before confirming the receipt', async () => {
  const calls = []
  const flow = refreshFixture({
    status: () => ({ version: { instance_id: 'old', data_revision: 1 } }),
    symbols: async () => { calls.push('symbols'); return publishedRefresh },
    libraries: async () => { calls.push('libraries'); return publishedRefresh },
    readStatus: async () => ({ ...publishedRefresh, version: { instance_id: 'new', data_revision: 1 } }),
  })
  const result = await flow.refreshMatchingViews({ instance_id: 'old', data_revision: 2 }, null)
  assert.equal(result.status, 'published')
  assert.deepEqual(calls, ['symbols', 'libraries', 'symbols', 'libraries'])
})

test('busy reads retry and a newer query discards an in-flight refresh', async () => {
  let calls = 0, key = 'A'
  const flow = refreshFixture({
    queryKey: () => key,
    symbols: async () => (++calls === 1 ? { status: 'failed', reason: 'busy' } : publishedRefresh),
  })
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
  const flow = refreshFixture({
    begin: () => allowed, end: () => calls.push('end'),
    readStatus: async () => ({ ...publishedRefresh, version }),
  })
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
