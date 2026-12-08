import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createSnapshotStore } from '../../src/plugin-host/model.ts'
import { createGraphicModel } from '../../../plugins/git_version/frontend/src/graphic-model.ts'

const tick = () => new Promise(resolve => setImmediate(resolve))

function fixture() {
  const requests = []
  const renders = []
  const main = { target: '/library', tab: 'diff', status: { data: { head_oid: 'head' } } }
  const tasks = {
    async run(action, args) {
      const store = createSnapshotStore({ state: 'running' })
      const call = { action, args, cancelled: 0,
        finish: (result, state = 'succeeded') => store.set({ state, result }) }
      requests.push(call)
      return { getSnapshot: store.getSnapshot, subscribe: store.subscribe,
        async cancel() { call.cancelled++; return { status: 'cancel_requested' } } }
    },
  }
  const graphics = { diffSymbol: (input, signal) => new Promise(resolve => renders.push({ input, signal, resolve })) }
  const model = createGraphicModel(createSnapshotStore, tasks, graphics, () => main)
  const object = name => ({ id: name, name, kind: 'symbol', status: 'M',
    file: { path: 'test.kicad_sym', old_path: null, before_sha256: 'a', after_sha256: 'b' } })
  const comparison = { repository_identity: '/library', scope: 'worktree', oid: null, diff_base: 'head' }
  const list = { ok: true, schema_version: 'graphic_diff_v1', comparison,
    items: [object('R1'), object('R2')], file_warnings: [], truncated: false }
  const source = name => ({ ok: true, comparison, item_id: name, before_content: 'old', after_content: 'new' })
  return { model, main, requests, renders, list, source }
}

test('graphical reads drop late data and switch body styles using verified cached sources', async () => {
  const { model, main, requests, renders, list, source } = fixture()
  model.sync()
  requests[0].finish(list)
  await tick()
  const [a, b] = model.getSnapshot().items.data.items
  model.select(a)
  model.select(b)
  await tick()
  assert.equal(requests[1].cancelled, 1)
  requests[1].finish(source('R1'))
  requests[2].finish(source('R2'))
  await tick()
  assert.equal(renders.length, 1)
  assert.equal(renders[0].input.after.symbolName, 'R2')
  model.changeView({ unit: 2, bodyStyle: 3 })
  assert.ok(renders[0].signal.aborted)
  renders[0].resolve({ overlaySvg: 'old' })
  renders[1].resolve({ overlaySvg: 'latest' })
  await tick()
  assert.equal(requests.length, 3)
  assert.equal(model.getSnapshot().diff.data.overlaySvg, 'latest')
  main.status.data.head_oid = 'another'
  model.sync()
  assert.equal(model.getSnapshot().selected, null)
  assert.equal(model.getSnapshot().diff.data, null)
  model.dispose()
})

test('graphical task cancellation waits for the actual terminal result', async () => {
  const { model, requests, list } = fixture()
  model.sync()
  model.cancelItems()
  await tick()
  assert.equal(requests[0].cancelled, 1)
  assert.equal(model.getSnapshot().items.phase, 'loading')
  assert.equal(model.getSnapshot().items.cancelling, true)
  requests[0].finish(list, 'cancelled')
  await tick()
  assert.equal(model.getSnapshot().items.phase, 'cancelled')
  model.dispose()
})
