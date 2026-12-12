import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createPluginScope } from '../../src/plugin-host/plugin-scope.ts'
import { createPluginContext } from '../../src/plugin-host/plugin-context.ts'
import { createContractRegistry } from '../../src/plugin-host/contracts.ts'
import { createSlotHost } from '../../src/plugin-host/slot-host.ts'
import { createPluginStateApi } from '../../src/plugin-host/plugin-state-api.ts'

// ---------- Plugin Scope ----------

test('effect runs setup immediately and releases once, early or at disposal', async () => {
  const scope = createPluginScope()
  const calls = []
  const early = scope.effect(() => {
    calls.push('setup')
    return () => calls.push('early')
  })
  scope.effect(() => () => calls.push('last'))
  assert.deepEqual(calls, ['setup'])
  early()
  early()
  await scope.dispose()
  assert.deepEqual(calls, ['setup', 'early', 'last'])
})

test('disposal starts synchronously in reverse order and shares one promise', async () => {
  const scope = createPluginScope()
  const calls = []
  let reentrant
  scope.add(() => calls.push(1))
  scope.add(() => { calls.push(2); reentrant = scope.dispose() })
  const pending = scope.dispose()
  assert.deepEqual(calls, [2, 1])
  assert.equal(pending, scope.dispose())
  assert.equal(pending, reentrant)
  await pending
})

test('throwing or rejecting cleanup reports the error and continues', async () => {
  const errors = []
  const calls = []
  const scope = createPluginScope({ onError: error => errors.push(error.message) })
  scope.add(() => calls.push('done'))
  scope.add(async () => { throw Error('async') })
  scope.add(() => { throw Error('sync') })
  await scope.dispose()
  assert.deepEqual(calls, ['done'])
  assert.deepEqual(errors.sort(), ['async', 'sync'])
})

test('scope becomes inactive immediately and waits for all asynchronous cleanups', async () => {
  const scope = createPluginScope()
  const gates = []
  for (let i = 0; i < 2; i++) scope.add(() => new Promise(resolve => gates.push(resolve)))
  let done = false
  const pending = scope.dispose().then(() => { done = true })
  assert.equal(scope.active, false)
  assert.equal(gates.length, 2)
  gates[0]()
  await new Promise(resolve => setImmediate(resolve))
  assert.equal(done, false)
  gates[1]()
  await pending
  assert.equal(done, true)
})

test('adding a cleanup after disposal runs it immediately and only once', async () => {
  const scope = createPluginScope()
  await scope.dispose()
  let count = 0
  const off = scope.add(() => count++)
  assert.equal(count, 1)
  off()
  assert.equal(count, 1)
})

// ---------- Plugin Context ----------

function contextFixture(t, consoleImpl) {
  const host = createSlotHost()
  const off = host.registerShell()
  const scope = createPluginScope()
  const contracts = createContractRegistry()
  const ctx = createPluginContext({ host, scope, contracts, identity: { id: 'probe', version: '1.0.0' }, consoleImpl })
  t.after(async () => { await scope.dispose(); off() })
  return { host, scope, contracts, ctx }
}

test('dispose listeners can be cancelled and unsupported events are diagnosed', async t => {
  const { ctx, host, scope } = contextFixture(t)
  let count = 0
  const cancel = ctx.on('dispose', () => count++)
  cancel()
  assert.throws(() => ctx.on('other', () => {}), TypeError)
  assert.equal(host.diagnostics.at(-1).code, 'sdk/unsupported-event')
  await scope.dispose()
  assert.equal(count, 0)
})

test('inactive contexts reject contributions without invoking registration callbacks', async t => {
  const { ctx, host, scope, contracts } = contextFixture(t)
  await scope.dispose()
  const slot = { name: 'demo.prototype.aux', kind: 'list' }
  const entry = { id: 'late', title: 'Late', render: () => null }
  ctx.slots.register(slot, entry)()
  ctx.slots.onDeclared(slot, () => assert.fail('late onDeclared'))()
  ctx.views.register(entry)()
  ctx.contracts.provide('late', '1.0.0', {})()
  ctx.effect(() => assert.fail('late setup'))()
  ctx.on('dispose', () => assert.fail('late listener'))()
  assert.equal(host.entries(slot.name).length, 0)
  assert.equal(host.entries('demo.prototype.page').length, 0)
  assert.equal(contracts.resolve('late'), null)
  assert.deepEqual(host.diagnostics.map(item => item.code), Array(6).fill('plugin/inactive-context'))
})

test('explicit contract versions win regardless of legacy provide order', t => {
  const { ctx, contracts, host } = contextFixture(t)
  ctx.provide('first', 0)
  assert.equal(contracts.resolve('first').version, '0.0.0')
  ctx.contracts.provide('first', '1.0.0', 1)
  ctx.contracts.provide('second', '1.0.0', 1)
  ctx.provide('second', 0)
  for (const name of ['first', 'second']) {
    assert.equal(contracts.resolve(name).version, '1.0.0')
    assert.equal(contracts.get(name), 1)
  }
  assert.equal(host.diagnostics.filter(item => item.code === 'sdk/deprecated-api').length, 1)
})

test('logger identifies the plugin', t => {
  const calls = []
  const { ctx } = contextFixture(t, { info: (...args) => calls.push(args) })
  ctx.logger.info('ready', 42)
  assert.deepEqual(calls, [['[plugin:probe]', 'ready', 42]])
})

// ---------- Plugin State API ----------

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

test('state client encodes ids and injects revision', async () => {
  const { fetchImpl, calls } = fakeFetch(() => ({
    status: 200,
    body: { ok: true, plugin_id: 'plugin/one', enabled: false, revision: 3 },
  }))
  const state = createPluginStateApi(fetchImpl)
  const reply = await state.set('plugin/one', false, 2)
  assert.equal(calls[0].path, '/api/plugins/plugin%2Fone/state')
  assert.deepEqual(JSON.parse(calls[0].options.body), { enabled: false, if_revision: 2 })
  assert.equal(reply.revision, 3)
})

test('state read and backend errors are surfaced', async () => {
  const { fetchImpl, calls } = fakeFetch((path) =>
    path.includes('missing')
      ? { status: 404, body: { ok: false, error: 'plugin_unknown' } }
      : { status: 200, body: { ok: true, enabled: true, revision: 0 } },
  )
  const state = createPluginStateApi(fetchImpl)
  assert.equal((await state.get('ok')).enabled, true)
  await assert.rejects(
    () => state.get('missing'),
    (error) => error.status === 404 && error.body?.error === 'plugin_unknown',
  )
  assert.equal(calls[0].path, '/api/plugins/ok/state')
})
