import test from 'node:test'
import assert from 'node:assert/strict'
import { createDesktopEvents, watchDesktopData } from '../../src/lib/desktopEvents.js'
import { createStatusModel } from '../../src/lib/desktopSession.js'

function fakeWorkerFactory() {
  const created = []
  const createWorker = () => {
    const messages = []
    let closed = false
    const worker = {
      onerror: null,
      port: {
        onmessage: null,
        onmessageerror: null,
        postMessage(msg) {
          messages.push(msg)
          if (msg?.type === 'renew') {
            queueMicrotask(() => {
              if (!closed) worker.port.onmessage?.({ data: { type: 'renewed' } })
            })
          }
        },
        close() { closed = true },
      },
      messages,
      emit(data) { worker.port.onmessage?.({ data }) },
      get closed() { return closed },
    }
    created.push(worker)
    return worker
  }
  return { createWorker, created }
}

test('createDesktopEvents attaches SharedWorker, deduplicates connection events and handles wake/expired', async () => {
  let clock = 1000
  const { createWorker, created } = fakeWorkerFactory()
  const events = createDesktopEvents({
    createWorker,
    renewIntervalMs: 60000,
    leaseTimeoutMs: 5000,
    now: () => clock,
  })
  const seen = []
  const unsub = events.subscribe(ev => seen.push(ev))
  const stop = events.start()

  assert.equal(created.length, 1)
  assert.deepEqual(created[0].messages, [{ type: 'renew' }])
  await new Promise(resolve => setTimeout(resolve, 10))

  created[0].emit({ type: 'connected' })
  created[0].emit({ type: 'connected' })
  assert.equal(events.isConnected(), true)
  assert.equal(seen.filter(e => e.type === 'connected').length, 1)

  created[0].emit({ type: 'expired' })
  assert.equal(created.length, 2, 'expired triggers clean re-attach')
  assert.equal(created[0].closed, true)

  created[1].emit({ type: 'connected' })
  clock += 6000
  created[1].onerror?.()
  assert.equal(events.isConnected(), false)

  unsub()
  stop()
})

test('createDesktopEvents degrades cleanly when SharedWorker is unsupported', () => {
  const events = createDesktopEvents({
    createWorker: () => { throw new Error('SharedWorker unsupported') },
  })
  const seen = []
  events.subscribe(ev => seen.push(ev))
  const stop = events.start()
  assert.equal(events.isConnected(), false)
  assert.deepEqual(seen, [])
  stop()
})

test('watchDesktopData retries status counts on busy/error and syncs on revision or instance_id change', async () => {
  const listeners = new Set()
  let connected = true
  const events = {
    isConnected: () => connected,
    subscribe(fn) { listeners.add(fn); return () => listeners.delete(fn) },
    emit(ev) { for (const fn of listeners) fn(ev) },
  }
  const statusModel = createStatusModel()
  statusModel.activate()

  const replies = [
    { ok: true, instance_id: 'host-1', data_revision: 1, symbols: 10, footprints: 2 },
    { ok: true, busy: true },
    new Error('transient read error'),
    { ok: true, instance_id: 'host-1', data_revision: 2, symbols: 12, footprints: 3 },
    { ok: true, instance_id: 'host-2', data_revision: 0, symbols: 5, footprints: 1 },
  ]
  const synced = []
  let calls = 0

  const readStatus = async () => {
    calls += 1
    const token = statusModel.beginRead()
    const reply = replies.shift()
    if (reply instanceof Error) return statusModel.fail(token, reply)
    const outcome = statusModel.publish(token, reply)
    if (outcome.status === 'published' && reply.instance_id) {
      return { ...outcome, version: { instance_id: reply.instance_id, data_revision: reply.data_revision } }
    }
    return outcome
  }

  const stop = watchDesktopData({
    events,
    readStatus,
    syncData(version) { synced.push(version); return true },
    retries: [15, 15, 15],
    debounceMs: 10,
  })

  await new Promise(resolve => setTimeout(resolve, 40))
  assert.equal(calls, 1)
  assert.equal(statusModel.getSnapshot().symbols, 10)
  assert.deepEqual(synced, [{ instance_id: 'host-1', data_revision: 1 }])

  // Busy then transient error keeps previous counts (stale=true) until retry succeeds.
  events.emit({ type: 'data.changed', data: { instance_id: 'host-1', data_revision: 2 } })
  await new Promise(resolve => setTimeout(resolve, 120))
  assert.equal(calls, 4)
  assert.equal(statusModel.getSnapshot().symbols, 12)
  assert.equal(statusModel.getSnapshot().stale, false)
  assert.deepEqual(synced.at(-1), { instance_id: 'host-1', data_revision: 2 })

  // Host restart changes instance_id even though data_revision resets to 0.
  events.emit({ type: 'connected' })
  await new Promise(resolve => setTimeout(resolve, 40))
  assert.equal(calls, 5)
  assert.equal(statusModel.getSnapshot().symbols, 5)
  assert.deepEqual(synced.at(-1), { instance_id: 'host-2', data_revision: 0 })

  stop()
})

test('watchDesktopData does not retry when published status lacks version', async () => {
  const listeners = new Set()
  const events = {
    isConnected: () => true,
    subscribe(fn) { listeners.add(fn); return () => listeners.delete(fn) },
  }
  let calls = 0
  const stop = watchDesktopData({
    events,
    readStatus: async () => { calls += 1; return { status: 'published', data: { symbols: 0, footprints: 0 } } },
    syncData: () => true,
    retries: [15, 15],
    debounceMs: 10,
  })
  await new Promise(resolve => setTimeout(resolve, 70))
  assert.equal(calls, 1)
  stop()
})

test('a caught-up symbol page still refreshes library metadata on data.changed', async (t) => {
  const visibleVersion = { instance_id: 'host', data_revision: 3 }
  let listener
  let pageReloads = 0
  let libraryReloads = 0
  const stop = watchDesktopData({
    events: {
      isConnected: () => false,
      subscribe(fn) { listener = fn; return () => { listener = null } },
    },
    readStatus: async () => ({ status: 'published', version: visibleVersion }),
    syncData(version) {
      if (version.data_revision > visibleVersion.data_revision) pageReloads += 1
      return true
    },
    refreshLibraries() { libraryReloads += 1 },
    debounceMs: 0,
  })
  t.after(stop)
  listener({ type: 'data.changed', data: visibleVersion })
  await new Promise(resolve => setTimeout(resolve, 20))
  assert.equal(pageReloads, 0)
  assert.equal(libraryReloads, 1)
})

test('SSE reconciles the latest deferred version and skips the confirmed commit read', async () => {
  let listener
  let locked = true
  let reads = 0
  const seen = []
  const version = data_revision => ({ instance_id: 'host', data_revision })
  const watch = watchDesktopData({
    events: { isConnected: () => false, subscribe: callback => { listener = callback; return () => {} } },
    canRead: () => !locked,
    readStatus: async () => { reads++; return { status: 'published' } },
    syncData: next => { seen.push(next); return true },
    debounceMs: 0,
    retries: [],
  })
  try {
    listener({ type: 'data.changed', data: version(2) })
    listener({ type: 'data.changed', data: version(4) })
    listener({ type: 'data.changed', data: version(3) })
    locked = false
    watch.resume(version(2))
    await new Promise(resolve => setTimeout(resolve, 20))
    assert.deepEqual(seen, [version(4)])
    locked = true
    listener({ type: 'data.changed', data: version(5) })
    locked = false
    watch.resume(version(5))
    await new Promise(resolve => setTimeout(resolve, 20))
    assert.equal(reads, 1)
  } finally { watch() }
})
