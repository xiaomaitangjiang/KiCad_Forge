import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createPluginScope } from '../../src/plugin-host/plugin-scope.js'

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
