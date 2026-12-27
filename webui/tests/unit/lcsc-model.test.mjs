import test from 'node:test'
import assert from 'node:assert/strict'
import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { createLcscModel } from '../../../plugins/lcsc_import/frontend/src/model.ts'
import { createTaskApi } from '../../../plugins/lcsc_import/frontend/src/task-adapter.ts'
import { parseSymbolLibraries, validateTargetLibrary } from '../../../plugins/lcsc_import/frontend/src/lcscImport.ts'

const deferred = () => { let resolve; const promise = new Promise(yes => { resolve = yes }); return { promise, resolve } }
const tick = () => new Promise(resolve => setImmediate(resolve))
const library = { id: '包-id', name: '元件库', symbol_path: 'C:/库/SYMS.KICAD_SYM', footprint_path: 'C:/库/封装' }
const catalog = { ok: true, can_create: false, libraries: [{ id: '', name: '空子库', path: '子目录/空.KICAD_SYM' }] }
const analyzed = id => ({ ok: true, plugin_result: { ok: true, lcsc_id: id, symbol_names: ['器件'], candidates: [], footprint_name: '封装' } })
function setup(overrides = {}) {
  const calls = []
  const api = { compLibraries: async () => [library], componentSymbolLibraries: async () => catalog,
    searchFootprints: async () => [],
    executePlugin: async (_plugin, body) => { calls.push(body); return body.action === 'analyze' ? analyzed(body.lcsc_id) : { ok: true, plugin_result: { ok: true, mode: 'new' } } },
    ...overrides.api,
  }
  const model = createLcscModel({ compLibraries: [library],
    pluginAction: { plugin: { id: 'lcsc' }, action: { name: 'Import', analyze_action: 'analyze' } },
    t: key => key, onRefresh: async () => {}, ...overrides, api })
  return { model, calls }
}
async function ready(model) {
  model.changePartNumber('C123'); await model.runLookup()
  model.selectTarget(library); model.confirmTarget(); await tick()
  model.selectSymbolLibrary({ mode: 'existing', path: '子目录/空.KICAD_SYM' }); model.confirmSymbolLibrary(); model.pickNew()
}

test('LCSC lookup drops reverse replies and synchronously prevents duplicate requests', async () => {
  const pending = [], { model } = setup({ api: { executePlugin: (_id, body) => { const p = deferred(); pending.push({ ...p, body }); return p.promise } } })
  model.changePartNumber('C1'); const a = model.runLookup(); await model.runLookup()
  assert.equal(pending.length, 1)
  model.changePartNumber('C2'); const b = model.runLookup()
  pending[1].resolve(analyzed('C2')); await b
  pending[0].resolve(analyzed('C1')); await a
  assert.equal(model.getSnapshot().device.id, 'C2')
  assert.equal(model.getSnapshot().looking, false)
  model.dispose()
})

test('LCSC preserves package/sub-library identity and retries only refresh after a committed write', async () => {
  let refreshes = 0
  const { model, calls } = setup({ onRefresh: async () => { if (++refreshes === 1) throw new Error('REFRESH-DOWN') } })
  await ready(model); await model.runImport()
  const imports = calls.filter(call => call.action === 'import')
  assert.equal(imports.length, 1)
  assert.equal(imports[0].target_component_library_id, '包-id')
  assert.equal(imports[0].symbol_library_choice.path, '子目录/空.KICAD_SYM')
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(model.getSnapshot().refreshError, 'REFRESH-DOWN')
  await model.runImport(); await model.refreshAfterImport()
  assert.equal(calls.filter(call => call.action === 'import').length, 1)
  assert.equal(refreshes, 2)
  model.dispose()
})

test('LCSC sends the confirmed target with the task and handles structured preflight rejection', async () => {
  let submitting = false
  let imports = 0
  const { model } = setup({ api: {
    compLibraries: async () => {
      assert.equal(submitting, false, 'confirmation does not re-read package choices')
      return [library]
    },
    componentSymbolLibraries: async () => {
      assert.equal(submitting, false, 'confirmation does not re-read symbol choices')
      return catalog
    },
    executePlugin: async (_plugin, body) => {
      if (body.action === 'analyze') return analyzed('C123')
      imports++
      assert.deepEqual(body.expected_target, {
        name: library.name, symbol_path: library.symbol_path, footprint_path: library.footprint_path,
        enabled: true, locked: false, protected: false,
      })
      return { ok: false, plugin_result: { ok: false, code: 'target_changed', error: 'changed',
        current_target: { ...library, symbol_path: 'C:/新目录' } } }
    },
  } })
  await ready(model)
  submitting = true
  await model.runImport()
  assert.equal(imports, 1)
  assert.equal(model.getSnapshot().step, 'target')
  assert.equal(model.getSnapshot().symbolChoice, null)
  assert.equal(model.getSnapshot().device.id, 'C123')
  model.dispose()
})

test('LCSC keeps the original ID after an unknown write and reconciles before sending again', async () => {
  const calls = []
  let committed = false
  const { model } = setup({ api: {
    executePlugin: async (_plugin, body) => {
      if (body.action === 'analyze') return analyzed('C123')
      calls.push(['write', body.operation_id])
      return { ok: false, uncertain: true, error: 'lost response' }
    },
    importOperation: async id => {
      calls.push(['read', id])
      return committed ? { ok: true, operationId: id, mode: 'new' } : null
    },
  } })
  await ready(model)
  await model.runImport()
  assert.equal(model.getSnapshot().resultUnknown, true)
  await model.runImport()
  assert.equal(model.getSnapshot().resultUnknown, true)
  committed = true
  await model.runImport()
  assert.equal(model.getSnapshot().completed, true)
  const [, id] = calls[0]
  assert.deepEqual(calls, [['write', id], ['read', id], ['read', id]])
  model.dispose()
})

test('LCSC reconciles an in-progress operation through 404 and refresh failure without another write', async () => {
  const writes = [], reads = []
  let refreshes = 0
  const { model } = setup({
    onRefresh: async () => { if (++refreshes === 1) throw new Error('offline') },
    api: {
      executePlugin: async (_plugin, body) => {
        if (body.action === 'analyze') return analyzed('C123')
        writes.push(body.operation_id)
        return { ok: false, plugin_result: { ok: false, code: 'operation_in_progress', error: 'In progress' } }
      },
      importOperation: async id => {
        reads.push(id)
        return reads.length < 2 ? null : { ok: true, operationId: id, mode: 'new' }
      },
    },
  })
  await ready(model)
  await model.runImport()
  assert.equal(model.getSnapshot().resultUnknown, true)
  assert.equal(model.getSnapshot().frozen, true)
  await model.runImport()
  assert.equal(model.getSnapshot().resultUnknown, true)
  await model.runImport()
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(model.getSnapshot().refreshError, 'offline')
  await model.runImport()
  await model.refreshAfterImport()
  assert.equal(refreshes, 2)
  assert.equal(writes.length, 1)
  assert.deepEqual(reads, [writes[0], writes[0]])
  model.dispose()
})

test('LCSC task bridge carries the failed uncertain terminal without duplicating submission', async () => {
  const handle = standardHandle()
  let submits = 0
  const api = createTaskApi({ tasks: { run: async () => { submits++; return handle } } })
  const result = api.executePlugin('plugin', { action: 'import', operation_id: 'uncertain' })
  await tick()
  handle.publish({ state: 'failed', uncertain: true, error: 'unknown commit' })
  const response = await result
  assert.equal(response.ok, false)
  assert.equal(response.uncertain, true)
  assert.equal(submits, 1)
  assert.equal(handle.listenerCount(), 0)
  api.dispose()
})

test('LCSC candidate UUID and query guard isolate same-name candidates and late search', async () => {
  const pending = deferred()
  const { model } = setup({ api: { searchFootprints: () => pending.promise } })
  await ready(model)
  model.pickCandidate({ id: 'uuid-B', name: 'same', footprint_status: 'available' }, 'manual')
  assert.equal(model.getSnapshot().choice.id, 'uuid-B')
  const searching = model.runManualSearch('old')
  model.changePartNumber('C999')
  pending.resolve([{ id: 'uuid-A', name: 'same', footprint_status: 'available' }]); await searching
  assert.equal(model.getSnapshot().manualResults, null)
  assert.equal(model.getSnapshot().choice, null)
  model.dispose()
})

test('LCSC view subscriptions may close while the committed task and refresh finish', async () => {
  const writing = deferred()
  let refreshes = 0
  const { model } = setup({ api: { executePlugin: async (_id, body) => body.action === 'analyze' ? analyzed('C123') : writing.promise }, onRefresh: async () => { refreshes++ } })
  await ready(model)
  let updates = 0
  const off = model.subscribe(() => updates++)
  const pending = model.runImport(); await tick(); off()
  const before = updates
  writing.resolve({ ok: true, plugin_result: { ok: true } }); await pending
  assert.equal(updates, before)
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(refreshes, 1)
  model.dispose()
})

test('LCSC suspend/replay invalidates old lookup; late dispose never publishes', async () => {
  const pending = deferred()
  const { model } = setup({ api: { executePlugin: () => pending.promise } })
  model.changePartNumber('C1'); const query = model.runLookup()
  model.suspend(); model.activate()
  pending.resolve(analyzed('C1')); await query
  assert.equal(model.getSnapshot().device, null)
  const snapshot = model.getSnapshot()
  model.dispose(); model.changePartNumber('C2')
  assert.equal(model.getSnapshot(), snapshot)
})

test('LCSC begins a new explicit import intent only after the committed write refresh succeeds', async () => {
  let refreshes = 0
  const { model, calls } = setup({ onRefresh: async () => { if (++refreshes === 1) throw new Error('REFRESH-DOWN') } })
  await ready(model); await model.runImport()
  const firstOperation = calls.find(call => call.action === 'import').operation_id
  assert.equal(typeof model.beginNewIntent, 'function')
  assert.equal(model.beginNewIntent(), false, 'A failed refresh must preserve the committed intent')
  assert.equal(model.getSnapshot().completed, true)
  await model.refreshAfterImport()
  const libraries = model.getSnapshot().compLibraries
  assert.equal(model.beginNewIntent(), true)
  const fresh = model.getSnapshot()
  assert.equal(fresh.completed, false)
  assert.equal(fresh.frozen, false)
  assert.equal(fresh.partNumber, '')
  assert.equal(fresh.device, null)
  assert.equal(fresh.target, null)
  assert.equal(fresh.choice, null)
  assert.equal(fresh.task, null)
  assert.equal(fresh.compLibraries, libraries)
  await ready(model); await model.runImport()
  const imports = calls.filter(call => call.action === 'import')
  assert.equal(imports.length, 2)
  assert.notEqual(imports[1].operation_id, firstOperation)
  model.dispose()
})

test('LCSC finishIntent closes a committed intent without requiring the refresh to succeed', async () => {
  let refreshes = 0
  const { model, calls } = setup({ onRefresh: async () => { if (++refreshes === 1) throw new Error('REFRESH-DOWN') } })
  await ready(model); await model.runImport()
  const firstOperation = calls.find(call => call.action === 'import').operation_id
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(model.getSnapshot().refreshSucceeded, false)
  const libraries = model.getSnapshot().compLibraries
  assert.equal(typeof model.finishIntent, 'function')
  assert.equal(model.finishIntent(), true, 'Finishing must not require a successful refresh')
  const fresh = model.getSnapshot()
  assert.equal(fresh.completed, false)
  assert.equal(fresh.frozen, false)
  assert.equal(fresh.partNumber, '')
  assert.equal(fresh.device, null)
  assert.equal(fresh.choice, null)
  assert.equal(fresh.task, null)
  assert.equal(fresh.compLibraries, libraries)
  // A finished intent allows a fresh import with a new operation id.
  await ready(model); await model.runImport()
  const imports = calls.filter(call => call.action === 'import')
  assert.equal(imports.length, 2)
  assert.notEqual(imports[1].operation_id, firstOperation)
  model.dispose()
})

test('LCSC finishIntent is refused before completion and while a refresh is in flight', async () => {
  const refresh = deferred()
  const { model } = setup({ onRefresh: () => refresh.promise })
  assert.equal(model.finishIntent(), false, 'Nothing committed yet')
  await ready(model)
  const writing = model.runImport(); await tick()
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(model.getSnapshot().refreshing, true)
  assert.equal(model.finishIntent(), false, 'In-flight refresh must not be interrupted')
  refresh.resolve(); await writing
  assert.equal(model.finishIntent(), true)
  model.dispose()
})

test('LCSC rejects late lookup handles so task display and cancellation follow the current request', async () => {
  const pending = []
  const { model } = setup({ api: { executePlugin: (_id, body, onTask) => {
    const request = deferred(); pending.push({ ...request, body, onTask }); return request.promise
  } } })
  function handle(id) {
    const store = createSnapshotStore({ id, action: 'analyze', state: 'running', cancelable: true })
    let cancellations = 0
    return { ...store, id, cancel: async () => { cancellations++ }, get cancellations() { return cancellations } }
  }
  model.changePartNumber('C1'); const first = model.runLookup()
  model.changePartNumber('C2'); const second = model.runLookup()
  const current = handle('C2'), stale = handle('C1')
  pending[1].onTask(current)
  assert.equal(model.getSnapshot().task.id, 'C2')
  pending[0].onTask(stale)
  assert.equal(model.getSnapshot().task.id, 'C2')
  await model.cancelTask()
  assert.equal(current.cancellations, 1)
  assert.equal(stale.cancellations, 0)
  pending[1].resolve(analyzed('C2')); await second
  pending[0].resolve(analyzed('C1')); await first
  assert.equal(model.getSnapshot().device.id, 'C2')
  assert.equal(model.getSnapshot().task.id, 'C2')
  model.dispose()
})

test('LCSC releases synchronous terminal subscriptions and ignores old import handles after reset', async () => {
  let subscriptions = 0, oldImportCallback
  const task = { id: 'instant', action: 'import', state: 'succeeded', cancelable: false }
  const handle = { id: task.id, getSnapshot: () => task, subscribe(listener) {
    subscriptions++; listener()
    let released = false
    return () => { if (!released) { released = true; subscriptions-- } }
  } }
  const { model } = setup({ api: { executePlugin: async (_id, body, onTask) => {
    if (body.action === 'analyze') return analyzed(body.lcsc_id)
    oldImportCallback = onTask
    onTask(handle)
    return { ok: true, plugin_result: { ok: true } }
  } } })
  await ready(model); await model.runImport()
  assert.equal(subscriptions, 0)
  assert.equal(model.getSnapshot().task.id, 'instant')
  assert.equal(model.beginNewIntent(), true)
  oldImportCallback(handle)
  assert.equal(model.getSnapshot().task, null)
  assert.equal(subscriptions, 0)
  model.dispose(); oldImportCallback(handle)
  assert.equal(subscriptions, 0)
})

test('LCSC keeps the committed intent frozen until an in-flight refresh finishes', async () => {
  const refresh = deferred()
  const { model } = setup({ onRefresh: () => refresh.promise })
  await ready(model)
  const writing = model.runImport(); await tick()
  assert.equal(model.getSnapshot().completed, true)
  assert.equal(model.getSnapshot().refreshing, true)
  assert.equal(model.beginNewIntent(), false)
  refresh.resolve(); await writing
  assert.equal(model.beginNewIntent(), true)
  model.dispose()
})

test('LCSC keeps no-op snapshot references and does not restart reads after disposal', async () => {
  let reads = 0, updates = 0
  const { model } = setup({ api: { compLibraries: async () => { reads++; return [] } } })
  const off = model.subscribe(() => { updates++; model.getSnapshot() })
  model.changePartNumber('C1')
  assert.equal(updates, 1)
  const snapshot = model.getSnapshot()
  model.changePartNumber('C1')
  assert.equal(model.getSnapshot(), snapshot)
  assert.equal(updates, 1)
  off(); model.dispose(); await model.start()
  assert.equal(reads, 0)
  assert.equal(model.getSnapshot(), snapshot)
})

// ---------- LCSC Task Adapter ----------

function fakeTasks({ states = ['running', 'succeeded'], result = { ok: true }, error = '' } = {}) {
  const calls = []
  return {
    calls,
    async run(action, args) {
      calls.push({ action, args })
      const finalState = states[states.length - 1]
      return {
        id: 'task-1',
        getSnapshot: () => ({ id: 'task-1', state: finalState, result, error }),
        subscribe: () => () => {},
        cancel: async () => ({ status: 'not_cancelable' }),
        done: Promise.resolve({ id: 'task-1', state: finalState, result, error }),
      }
    },
    async get() {
      return { task_id: 'task-1', state: states[states.length - 1], result, error }
    },
  }
}

function standardHandle() {
  let snapshot = { id: 'public-task', action: 'import', state: 'running', cancelable: true }
  const listeners = new Set()
  return {
    id: snapshot.id,
    getSnapshot: () => snapshot,
    subscribe(listener) { listeners.add(listener); return () => listeners.delete(listener) },
    cancel: async () => ({ status: 'cancel_requested' }),
    publish(value) { snapshot = { ...snapshot, ...value }; for (const notify of listeners) notify() },
    listenerCount: () => listeners.size,
  }
}

test('adapter strips action and forwards the rest as task args', async () => {
  const tasks = fakeTasks()
  const api = createTaskApi({ tasks, libraries: {}, footprints: {} })
  const wrapper = await api.executePlugin('plugin', {
    action: 'analyze',
    lcsc_id: 'C123',
    target_component_library_id: 'pkg',
  })
  assert.deepEqual(tasks.calls[0], {
    action: 'analyze',
    args: { lcsc_id: 'C123', target_component_library_id: 'pkg' },
  })
  assert.deepEqual(wrapper, { ok: true, plugin_result: { ok: true } })
})

test('failed and cancelled tasks never look successful', async () => {
  for (const state of ['failed', 'cancelled']) {
    const tasks = fakeTasks({ states: [state], error: `${state} reason` })
    const api = createTaskApi({ tasks, libraries: {}, footprints: {} })
    const wrapper = await api.executePlugin('plugin', { action: 'import', lcsc_id: 'C1' })
    assert.equal(wrapper.ok, false)
    assert.match(wrapper.error, new RegExp(state))
  }
})

test('task submission errors are surfaced as plugin errors', async () => {
  const tasks = {
    run: async () => { throw Object.assign(new Error('plugin_disabled'), { status: 403 }) },
    get: async () => null,
  }
  const api = createTaskApi({ tasks, libraries: {}, footprints: {} })
  const wrapper = await api.executePlugin('plugin', { action: 'import' })
  assert.deepEqual(wrapper, { ok: false, error: 'plugin_disabled', uncertain: false })
})

test('symbol library normalization preserves snake_case parse shape and unregistered empty ids', async () => {
  const row = { id: '', name: '空库', path: '目录/空库.kicad_sym' }
  const api = createTaskApi({
    tasks: {}, footprints: {}, libraries: {
      componentSymbolLibraries: async () => ({ libraries: [row], canCreate: false, caseSensitive: false }),
    },
  })
  const value = await api.componentSymbolLibraries('pkg')
  assert.equal(value.can_create, false)
  const catalog = parseSymbolLibraries(value)
  assert.deepEqual(catalog, { ok: true, libraries: [row], canCreate: false, caseSensitive: false })
  assert.equal(catalog.libraries[0].id, '')
})

test('SDK component library and footprint bridges preserve legacy fields without mutating input', async () => {
  const compVal = {
    id: 'pkg', name: 'Components', symbolPath: 'D:/组件/库.kicad_sym',
    footprintPath: 'D:/组件/库.pretty', enabled: true, locked: false, isProtected: false,
  }
  const compBefore = structuredClone(compVal)
  const fpVal = {
    footprintId: 'fp-1', name: 'SOIC', padCount: 0,
    footprintStatus: 'stale', reason: 'missing_file', score: 0,
  }
  const fpBefore = structuredClone(fpVal)
  const api = createTaskApi({
    tasks: {},
    libraries: { componentLibraries: async () => [compVal] },
    footprints: { search: async (...args) => { assert.deepEqual(args, ['SOIC', 'sym-1']); return [fpVal] } },
  })
  const [legacyComp] = await api.compLibraries()
  assert.equal(validateTargetLibrary(legacyComp).ok, true)
  assert.equal(legacyComp.symbol_path, compVal.symbolPath)
  assert.equal(legacyComp.footprint_path, compVal.footprintPath)
  assert.equal(legacyComp.is_protected, false)
  assert.deepEqual(compVal, compBefore)

  const [legacyFp] = await api.searchFootprints('SOIC', 'sym-1')
  assert.equal(legacyFp.id, 'fp-1')
  assert.equal(legacyFp.pad_count, 0)
  assert.equal(legacyFp.footprint_status, 'stale')
  assert.equal(legacyFp.footprint_reason, 'missing_file')
  assert.deepEqual(fpVal, fpBefore)
})

test('adapter exposes the task handle and waits through public TaskHandle subscription', async () => {
  const handle = standardHandle()
  const api = createTaskApi({ tasks: { run: async () => handle }, libraries: {}, footprints: {} })
  let seen = null
  let completed = false
  const result = api.executePlugin('plugin', { action: 'import' }, (h) => { seen = h.getSnapshot() })
    .then((value) => { completed = true; return value })
  await Promise.resolve()
  await Promise.resolve()
  assert.equal(seen?.id, 'public-task')
  assert.equal(completed, false)
  assert.equal(handle.listenerCount(), 1)
  handle.publish({ state: 'succeeded', result: { ok: true, symbol_id: 'sym-1' } })
  assert.deepEqual(await result, { ok: true, plugin_result: { ok: true, symbol_id: 'sym-1' } })
  assert.equal(handle.listenerCount(), 0)
})

test('releasing the bridge removes pending subscriptions and tolerates React effect replay', async () => {
  const handle = standardHandle()
  let cancelled = false
  handle.cancel = async () => { cancelled = true }
  const api = createTaskApi({ tasks: { run: async () => handle }, libraries: {}, footprints: {} })
  const pending = api.executePlugin('plugin', { action: 'import' })
  await Promise.resolve()
  assert.equal(handle.listenerCount(), 1)
  api.dispose()
  assert.equal(handle.listenerCount(), 0)
  assert.equal((await pending).ok, false)
  assert.equal(cancelled, false)

  const replayHandle = standardHandle()
  let releaseSubmission
  let submissions = 0
  const replayApi = createTaskApi({
    libraries: {}, footprints: {}, tasks: {
      run: async () => {
        submissions += 1
        if (submissions === 1) await new Promise((resolve) => { releaseSubmission = resolve })
        return replayHandle
      },
    },
  })
  const earlier = replayApi.executePlugin('plugin', { action: 'import' })
  replayApi.dispose()
  releaseSubmission()
  assert.equal((await earlier).ok, false)
  assert.equal(replayHandle.listenerCount(), 0)
  replayHandle.publish({ state: 'succeeded', result: { ok: true } })
  assert.equal((await replayApi.executePlugin('plugin', { action: 'import' })).ok, true)
})

test('task bridge retains a host rejection message from a different realm', async () => {
  const tasks = { async run() { throw { message: 'Target library is locked', status: 409 } } }
  const reply = await createTaskApi({ tasks }).executePlugin('plugin', { action: 'import' })
  assert.deepEqual(reply, { ok: false, error: 'Target library is locked', uncertain: false })
})
