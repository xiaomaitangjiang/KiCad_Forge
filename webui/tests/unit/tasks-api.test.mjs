import { test } from 'node:test'
import assert from 'node:assert/strict'
import { createTasksApi, createImportsApi } from '../../src/plugin-host/tasks-api.ts'

function fakeFetch(handler) {
  const calls = []
  const fetchImpl = async (path, options) => {
    calls.push({ path, options })
    const result = await handler(path, options)
    return {
      ok: result.status >= 200 && result.status < 300,
      status: result.status,
      async json() {
        return result.body
      },
    }
  }
  return { fetchImpl, calls }
}

function fakeClock() {
  let now = 0
  let nextId = 1
  const timers = new Map()
  return {
    setTimer(fn, delay = 0) {
      const id = nextId++
      timers.set(id, { at: now + Math.max(0, delay), fn })
      return id
    },
    clearTimer(id) {
      if (id !== undefined) timers.delete(id)
    },
    async advance(ms) {
      const target = now + ms
      while (true) {
        await Promise.resolve()
        await new Promise(resolve => setImmediate(resolve))
        let earliest = null
        for (const [id, entry] of timers) {
          if (entry.at <= target && (!earliest || entry.at < earliest.entry.at)) {
            earliest = { id, entry }
          }
        }
        if (!earliest) break
        timers.delete(earliest.id)
        now = earliest.entry.at
        earliest.entry.fn()
      }
      now = target
      await new Promise(resolve => setImmediate(resolve))
    },
  }
}

test('a terminal short read cancel receipt fetches its result before ending the subscription', async (t) => {
  let cancelled = false
  const events = { isConnected: () => true, subscribe: () => () => {} }
  const { fetchImpl } = fakeFetch(path => {
    if (path === '/api/tasks') return { status: 201, body: {
      task_id: 'short', state: 'queued', result_retention: 'short_read',
    } }
    if (path.endsWith('/cancel')) {
      cancelled = true
      return { status: 200, body: { task_id: 'short', status: 'terminal', state: 'succeeded', result_omitted: true } }
    }
    return { status: 200, body: cancelled
      ? { task_id: 'short', state: 'succeeded', result: { ok: true } }
      : { task_id: 'short', state: 'running' } }
  })
  const tasks = createTasksApi('fixture', fetchImpl, { events })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('changed_items')
  await handle.cancel()
  await new Promise(resolve => setTimeout(resolve, 30))
  assert.deepEqual((await handle.done).result, { ok: true })
})

test('an evicted short read task settles and reports result expiry', async (t) => {
  const { fetchImpl } = fakeFetch(path => path === '/api/tasks'
    ? { status: 201, body: { task_id: 'short', state: 'queued', result_retention: 'short_read' } }
    : { status: 404, body: { error_code: 'task_not_found' } })
  const tasks = createTasksApi('fixture', fetchImpl, { events: { isConnected: () => true, subscribe: () => () => {} } })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('item_source')
  await new Promise(resolve => setTimeout(resolve, 30))
  assert.equal((await handle.done).resultExpired, true)
})

test('SSE reconciles early task events and reads the complete terminal result', async (t) => {
  const clock = fakeClock()
  let listener
  const events = { isConnected: () => true, subscribe(fn) { listener = fn; return () => { listener = null } } }
  let complete = false, failOnce = true
  const { fetchImpl, calls } = fakeFetch(path => {
    if (path === '/api/tasks') return { status: 201, body: { task_id: 'sse-task', state: 'queued' } }
    if (complete && failOnce) { failOnce = false; return { status: 503, body: {} } }
    return { status: 200, body: complete
      ? { task_id: 'sse-task', state: 'succeeded', result: { ok: true }, event_revision: 3 }
      : { task_id: 'sse-task', state: 'running', event_revision: 2 } }
  })
  const tasks = createTasksApi('owner', fetchImpl, { events, setTimer: clock.setTimer, clearTimer: clock.clearTimer })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('import', {})
  await clock.advance(320)
  assert.equal(handle.getSnapshot().state, 'running')
  assert.equal(calls.length, 2, 'healthy SSE does not keep polling after the one reconciliation')
  complete = true
  listener({ type: 'task.updated', data: { task_id: 'sse-task', state: 'succeeded', revision: 3 } })
  await clock.advance(25)
  assert.equal(handle.getSnapshot().state, 'running', 'terminal summary must not release the handle')
  await clock.advance(1000)
  const terminal = await handle.done
  assert.equal(terminal?.state, 'succeeded')
  assert.deepEqual(terminal.result, { ok: true })
  assert.equal(listener, null)
})

test('SSE reconciles an early terminal task even when event raced ahead of POST /api/tasks', async (t) => {
  let listener
  const events = { isConnected: () => true, subscribe(fn) { listener = fn; return () => { listener = null } } }
  const { fetchImpl, calls } = fakeFetch(path => {
    if (path === '/api/tasks') return { status: 201, body: { task_id: 'fast-task', state: 'queued' } }
    return { status: 200, body: { task_id: 'fast-task', state: 'succeeded', result: { ok: true, fast: 1 }, event_revision: 4 } }
  })
  const tasks = createTasksApi('owner', fetchImpl, { events })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('import', {})
  const terminal = await Promise.race([handle.done, new Promise(resolve => setTimeout(() => resolve(null), 1000))])
  assert.equal(terminal?.state, 'succeeded')
  assert.deepEqual(terminal?.result, { ok: true, fast: 1 })
  assert.equal(calls.filter(c => c.path === '/api/tasks/fast-task').length, 1)
  assert.equal(listener, null)
})

test('SSE disconnect falls back to 250ms polling and reconnect reconciles missed terminal result', async (t) => {
  const clock = fakeClock()
  let listener
  let connected = true
  const events = { isConnected: () => connected, subscribe(fn) { listener = fn; return () => { listener = null } } }
  let serverState = 'running'
  const { fetchImpl, calls } = fakeFetch(path => {
    if (path === '/api/tasks') return { status: 201, body: { task_id: 'drop-task', state: 'running' } }
    return {
      status: 200,
      body: serverState === 'succeeded'
        ? { task_id: 'drop-task', state: 'succeeded', result: { ok: true, recovered: true }, event_revision: 5 }
        : { task_id: 'drop-task', state: 'running', event_revision: 1 },
    }
  })
  const tasks = createTasksApi('owner', fetchImpl, { events, setTimer: clock.setTimer, clearTimer: clock.clearTimer })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('import', {})
  await clock.advance(60)
  const beforeDisconnect = calls.length
  connected = false
  listener({ type: 'disconnected' })
  await clock.advance(560)
  assert.ok(calls.length > beforeDisconnect + 1, 'disconnected SSE must fall back to 250ms polling')
  serverState = 'succeeded'
  connected = true
  listener({ type: 'connected' })
  await clock.advance(10)
  const terminal = await handle.done
  assert.equal(terminal?.state, 'succeeded')
  assert.deepEqual(terminal?.result, { ok: true, recovered: true })
  assert.equal(listener, null)
})

test('non-terminal SSE update normalizes empty phase without extra GETs', async (t) => {
  let listener
  const events = { isConnected: () => true, subscribe(fn) { listener = fn; return () => { listener = null } } }
  const { fetchImpl, calls } = fakeFetch(path => {
    if (path === '/api/tasks') return { status: 201, body: { task_id: 'phase-task', state: 'queued' } }
    return { status: 200, body: { task_id: 'phase-task', state: 'running', event_revision: 1 } }
  })
  const tasks = createTasksApi('owner', fetchImpl, { events })
  t.after(() => tasks.dispose())
  const handle = await tasks.run('status', {})
  await new Promise(resolve => setTimeout(resolve, 50))
  const getsBefore = calls.filter(c => c.path === '/api/tasks/phase-task').length
  listener({ type: 'task.updated', data: { task_id: 'phase-task', state: 'running', phase: '', cancelable: true, revision: 2 } })
  await new Promise(resolve => setTimeout(resolve, 50))
  assert.equal(handle.getSnapshot().phase, undefined)
  assert.equal(handle.getSnapshot().cancelable, true)
  assert.equal(calls.filter(c => c.path === '/api/tasks/phase-task').length, getsBefore)
})

test('task client injects the owning plugin identity and never accepts another id', async (t) => {
  const { fetchImpl, calls } = fakeFetch(() => ({ status: 200, body: { ok: true, task_id: 't1' } }))
  const tasks = createTasksApi('plugin.one', fetchImpl)
  t.after(() => tasks.dispose())
  await tasks.run('import', { target: 'lib' })
  assert.equal(calls[0].path, '/api/tasks')
  assert.deepEqual(JSON.parse(calls[0].options.body), {
    plugin_id: 'plugin.one',
    action: 'import',
    args: { target: 'lib' },
  })
})

test('task get/cancel/list use encoded ids', async () => {
  const { fetchImpl, calls } = fakeFetch((path) => ({ status: 200, body: { ok: true, path } }))
  const tasks = createTasksApi('plugin/one', fetchImpl)
  await tasks.get('task 1')
  await tasks.cancel('task 1')
  await tasks.list()
  assert.equal(calls[0].path, '/api/tasks/task%201')
  assert.equal(calls[1].path, '/api/tasks/task%201/cancel')
  assert.equal(calls[2].path, '/api/plugins/plugin%2Fone/tasks')
  assert.equal(calls[1].options.method, 'POST')
})

test('operation lookup is read-only and surfaces host errors', async () => {
  const { fetchImpl, calls } = fakeFetch((path) =>
    path.endsWith('/missing')
      ? { status: 404, body: { ok: false, error: 'operation_not_found' } }
      : { status: 200, body: { ok: true, operation_id: 'op' } },
  )
  const tasks = createTasksApi('plugin.one', fetchImpl)
  assert.deepEqual(await tasks.operation('op-1'), { ok: true, operation_id: 'op' })
  await assert.rejects(
    () => tasks.operation('missing'),
    (error) => error.status === 404 && error.body?.error === 'operation_not_found',
  )
  assert.equal(calls[0].path, '/api/imports/operations/op-1')
})

test('cancel statuses are passed through without local state invention', async () => {
  const { fetchImpl } = fakeFetch(() => ({
    status: 200,
    body: { ok: true, status: 'not_cancelable' },
  }))
  const tasks = createTasksApi('plugin.one', fetchImpl)
  assert.equal((await tasks.cancel('t1')).status, 'not_cancelable')
})

test('get and list expose public task snapshots rather than HTTP DTOs', async () => {
  const wire = { task_id: 't1', action: 'analyze', state: 'succeeded', cancelable: false,
    result: { ok: true }, cancel_requested: true }
  const { fetchImpl } = fakeFetch((path) => ({ status: 200,
    body: path.endsWith('/tasks') ? { ok: true, tasks: [wire] } : { ok: true, ...wire } }))
  const tasks = createTasksApi('owner', fetchImpl)
  const snapshot = await tasks.get('t1')
  assert.equal(snapshot.id, 't1')
  assert.equal(snapshot.cancelRequested, true)
  assert.equal('task_id' in snapshot, false)
  const list = await tasks.list()
  assert.ok(Array.isArray(list))
  assert.deepEqual(list, [snapshot])
})

test('get returns null only for a missing task and preserves other host errors', async () => {
  const { fetchImpl } = fakeFetch((path) => path.endsWith('/missing')
    ? { status: 404, body: { error_code: 'task_not_found', error: 'Task not found' } }
    : { status: 503, body: { error_code: 'unavailable', error: 'Service unavailable' } })
  const tasks = createTasksApi('owner', fetchImpl)
  assert.equal(await tasks.get('missing'), null)
  await assert.rejects(() => tasks.get('other'),
    (error) => error.status === 503 && error.code === 'unavailable')
})

const provider = 'com.kicad_forge.lcsc_import'

function importFixture({ initialState = 'succeeded', analysisFailure = false } = {}) {
  const records = new Map()
  const analysis = { ok: true, lcsc_id: 'C123', symbol_names: ['Probe'],
    footprint_name: 'Probe_FP', model_name: 'Probe_3D',
    candidates: [{ id: 'fp-1', name: 'Probe_FP', library: 'Package', pad_count: 8,
      footprint_status: 'stale', footprint_reason: 'missing_file' }], warning: '' }
  const result = { ok: true, noop: true, replayed: true, operation_id: 'op-1', lcsc_id: 'C123',
    symbol_id: 'sym-1', symbol_name: 'Probe', footprint_id: 'fp-1',
    footprint_reference: 'Package:Probe_FP', mode: 'reuse', created_library: false, warnings: ['notice'] }
  const fixture = fakeFetch((path, options) => {
    if (path === '/api/tasks') {
      const request = JSON.parse(options.body)
      const id = `t${records.size + 1}`
      const record = { task_id: id, action: request.action, state: initialState, cancelable: false,
        result: request.action === 'analyze' ? analysis : result }
      if (analysisFailure && request.action === 'analyze') {
        record.state = 'failed'
        record.result = { ok: false, error: 'conversion failed' }
        record.error = 'conversion failed'
      }
      records.set(id, record)
      return { status: 200, body: { ok: true, ...record } }
    }
    if (path.startsWith('/api/imports/operations/')) {
      return path.endsWith('/missing')
        ? { status: 404, body: { error_code: 'operation_not_found', error: 'Not found' } }
        : { status: 200, body: { ok: true, operation_id: 'op-1', result } }
    }
    const record = records.get(path.split('/')[3])
    if (record) return { status: 200, body: { ok: true, ...record, state: 'succeeded' } }
    throw new Error(`Unexpected fixture request: ${path}`)
  })
  const tasks = createTasksApi('community.consumer', fixture.fetchImpl)
  const imports = createImportsApi(tasks, fixture.fetchImpl)
  return { ...fixture, tasks, imports }
}

test('imports analyze selects the provider and normalizes the real Python response', async (t) => {
  const fixture = importFixture()
  t.after(() => { fixture.tasks.dispose?.(); fixture.imports.dispose?.() })
  const analysis = await fixture.imports.analyze({ provider, externalId: 'C123' })
  assert.deepEqual(JSON.parse(fixture.calls[0].options.body), {
    plugin_id: provider, action: 'analyze', args: { lcsc_id: 'C123' },
  })
  assert.deepEqual(analysis, { externalId: 'C123', symbolNames: ['Probe'], footprintName: 'Probe_FP',
    modelName: 'Probe_3D', candidates: [{ footprintId: 'fp-1', name: 'Probe_FP', library: 'Package', padCount: 8,
      footprintStatus: 'stale', reason: 'missing_file' }], warning: '' })
  await fixture.tasks.run('status')
  assert.equal(JSON.parse(fixture.calls.at(-1).options.body).plugin_id, 'community.consumer',
    'Imports provider selection cannot change the caller tasks identity')
  const aliasAnalysis = await fixture.imports.analyze({ provider: 'lcsc', externalId: 'C1' })
  assert.equal(aliasAnalysis.externalId, 'C123')
  const aliasBody = JSON.parse(fixture.calls.at(-1).options.body)
  assert.equal(aliasBody.plugin_id, provider)
  assert.equal(aliasBody.args.lcsc_id, 'C1')
})

for (const symbolLibraryChoice of [{ mode: 'new', name: 'Device' }, { mode: 'existing', path: 'sub/Device.kicad_sym' }]) {
  for (const footprintChoice of [{ mode: 'reuse', footprintId: 'fp-1' }, { mode: 'new' }]) {
    test(`imports commit maps ${symbolLibraryChoice.mode} symbol library / ${footprintChoice.mode} footprint and every result field`, async (t) => {
      const fixture = importFixture()
      t.after(() => { fixture.tasks.dispose?.(); fixture.imports.dispose?.() })
      const handle = await fixture.imports.commit({ provider, externalId: 'C123',
        targetComponentLibraryId: 'pkg-1', symbolLibraryChoice, footprintChoice, operationId: 'op-1' })
      assert.deepEqual(JSON.parse(fixture.calls[0].options.body), {
        plugin_id: provider, action: 'import', args: {
          lcsc_id: 'C123', target_component_library_id: 'pkg-1',
          symbol_library_choice: symbolLibraryChoice,
          footprint_choice: footprintChoice.mode === 'reuse'
            ? { mode: 'reuse', footprint_id: 'fp-1' } : { mode: 'new' }, operation_id: 'op-1',
        },
      })
      const snapshot = handle.getSnapshot()
      assert.equal(snapshot.id, 't1')
      assert.equal(typeof handle.subscribe, 'function')
      assert.equal(typeof handle.cancel, 'function')
      assert.equal((await handle.done), snapshot, 'done and getSnapshot expose the same mapped result')
      assert.deepEqual(snapshot.result, { ok: true, noop: true, replayed: true, operationId: 'op-1', externalId: 'C123',
        symbolId: 'sym-1', symbolName: 'Probe', footprintId: 'fp-1',
        footprintReference: 'Package:Probe_FP', mode: 'reuse', createdLibrary: false, warnings: ['notice'] })
    })
  }
}

test('imports operation uses the same public result mapping and returns null for an unknown operation', async (t) => {
  const fixture = importFixture()
  t.after(() => fixture.imports.dispose?.())
  const result = await fixture.imports.operation('op-1')
  assert.equal(result.operationId, 'op-1')
  assert.equal(result.footprintReference, 'Package:Probe_FP')
  assert.equal('operation_id' in result, false)
  assert.equal(await fixture.imports.operation('missing'), null)
})

test('imports analyze propagates failed task results', async (t) => {
  const fixture = importFixture({ analysisFailure: true })
  t.after(() => fixture.imports.dispose?.())
  await assert.rejects(() => fixture.imports.analyze({ provider, externalId: 'C123' }), /conversion failed/)
})

test('disposing a task client stops its handles and rejects new work', async (t) => {
  const fixture = importFixture({ initialState: 'running' })
  const handle = await fixture.tasks.run('status')
  t.after(() => handle.dispose?.())
  let published = 0
  handle.subscribe(() => { published += 1 })
  fixture.tasks.dispose()
  await new Promise((resolve) => setTimeout(resolve, 20))
  assert.equal(fixture.calls.length, 1, 'No pending timer may read task state after disposal')
  assert.equal(published, 0)
  await assert.rejects(() => fixture.tasks.run('status'), /disposed/)
})

test('imports normalize polled results before notifying subscribers and settling done', async (t) => {
  const fixture = importFixture({ initialState: 'queued' })
  t.after(() => fixture.imports.dispose())
  const handle = await fixture.imports.commit({ provider, externalId: 'C123',
    targetComponentLibraryId: 'pkg', symbolLibraryChoice: { mode: 'new', name: 'Device' },
    footprintChoice: { mode: 'reuse', footprintId: 'fp-1' } })
  const snapshots = []
  handle.subscribe(() => snapshots.push(handle.getSnapshot()))
  // A bounded watchdog keeps Node alive while the implementation's polling
  // timer remains unref'ed, and makes a broken settlement fail explicitly.
  let watchdog
  const terminal = await Promise.race([handle.done, new Promise((_, reject) => {
    watchdog = setTimeout(() => reject(new Error('Task did not reach its terminal state')), 1000)
  })]).finally(() => clearTimeout(watchdog))
  assert.equal(terminal.state, 'succeeded')
  assert.equal(terminal.result.operationId, 'op-1')
  assert.equal(terminal.result.footprintId, 'fp-1')
  assert.equal(snapshots.at(-1), terminal)
  assert.equal(handle.getSnapshot(), terminal)
})

test('disposal aborts an in-flight task read and ignores its late result', async (t) => {
  let resolveRead
  let readSignal
  let observedRead
  const started = new Promise((resolve) => { observedRead = resolve })
  const { fetchImpl } = fakeFetch(async (path, options) => {
    if (path === '/api/tasks') return { status: 200,
      body: { ok: true, task_id: 'slow', state: 'running' } }
    readSignal = options.signal
    observedRead()
    return new Promise((resolve) => { resolveRead = resolve })
  })
  const tasks = createTasksApi('owner', fetchImpl)
  t.after(() => tasks.dispose())
  const handle = await tasks.run('status')
  let notifications = 0
  handle.subscribe(() => { notifications += 1 })
  let watchdog
  await Promise.race([started, new Promise((_, reject) => {
    watchdog = setTimeout(() => reject(new Error('Task polling did not start')), 1000)
  })]).finally(() => clearTimeout(watchdog))
  tasks.dispose()
  assert.equal(readSignal.aborted, true)
  resolveRead({ status: 200, body: { task_id: 'slow', state: 'succeeded' } })
  await new Promise((resolve) => setImmediate(resolve))
  assert.equal(notifications, 0)
  assert.equal(handle.getSnapshot().state, 'running')
})
