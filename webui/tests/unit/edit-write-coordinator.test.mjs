import test from 'node:test'
import assert from 'node:assert/strict'
import { createEditWriteCoordinator } from '../../src/editing/write-coordinator.ts'

test('host writes share a synchronous gate and uncertain history gets one read-only reconciliation', async () => {
  let busy = false, uncertain = false, reads = 0, resolve
  const messages = []
  const pending = new Promise(done => { resolve = done })
  const model = createEditWriteCoordinator({
    isWriteBusy: () => busy, isWriteUncertain: () => uncertain,
    clearWriteUncertain: () => { uncertain = false }, setExternalBusy: value => { busy = value },
  }, {
    history: async () => { reads++; return pending },
    libraries: async () => {}, symbols: async () => {},
    notify: key => messages.push(key),
  })
  assert.equal(model.begin(), true)
  assert.equal(model.begin(), false)
  model.end()
  uncertain = true
  assert.equal(model.begin(), false)
  const first = model.reconcile()
  assert.equal(first, model.reconcile())
  resolve({ status: 'published' })
  assert.equal(await first, true)
  assert.equal(reads, 1)
  assert.equal(model.begin(), true)
  assert.deepEqual(messages, ['topbar.editBusy', 'topbar.editUnknown', 'topbar.editUnknownRecovered'])
})
