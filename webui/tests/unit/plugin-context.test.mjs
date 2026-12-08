import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createPluginScope } from '../../src/plugin-host/plugin-scope.ts'
import { createPluginContext } from '../../src/plugin-host/plugin-context.ts'
import { createContractRegistry } from '../../src/plugin-host/contracts.ts'
import { createSlotHost } from '../../src/plugin-host/slot-host.ts'

function fixture(t, consoleImpl) {
  const host = createSlotHost()
  const off = host.registerShell()
  const scope = createPluginScope()
  const contracts = createContractRegistry()
  const ctx = createPluginContext({ host, scope, contracts, identity: { id: 'probe', version: '1.0.0' }, consoleImpl })
  t.after(async () => { await scope.dispose(); off() })
  return { host, scope, contracts, ctx }
}

test('dispose listeners can be cancelled and unsupported events are diagnosed', async t => {
  const { ctx, host, scope } = fixture(t)
  let count = 0
  const cancel = ctx.on('dispose', () => count++)
  cancel()
  assert.throws(() => ctx.on('other', () => {}), TypeError)
  assert.equal(host.diagnostics.at(-1).code, 'sdk/unsupported-event')
  await scope.dispose()
  assert.equal(count, 0)
})

test('inactive contexts reject contributions without invoking registration callbacks', async t => {
  const { ctx, host, scope, contracts } = fixture(t)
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
  const { ctx, contracts, host } = fixture(t)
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
  const { ctx } = fixture(t, { info: (...args) => calls.push(args) })
  ctx.logger.info('ready', 42)
  assert.deepEqual(calls, [['[plugin:probe]', 'ready', 42]])
})
