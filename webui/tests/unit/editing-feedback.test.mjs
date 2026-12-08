import test from 'node:test'
import assert from 'node:assert/strict'
import { api } from '../../src/api.ts'
import { createObjectCommands } from '../../src/editing/object-commands.ts'
import { createEditingRuntime } from '../../src/editing/runtime.ts'
import { editFeedback } from '../../src/editing/feedback.ts'

test('copy returns a completed object result through the menu dispatcher', async t => {
  t.mock.method(api, 'exportSymbols', async () => ({ items: [{ uuid: 'a', name: 'Part' }] }))
  const navigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { clipboard: { writeText: async () => {} } } })
  t.after(() => navigator ? Object.defineProperty(globalThis, 'navigator', navigator) : delete globalThis.navigator)
  const runtime = createEditingRuntime()
  runtime.setObjectProvider({
    getState: () => ({ domain: 'symbols', supported: true, count: 1 }),
    handlers: createObjectCommands({ getIds: () => ['a'], translate: key => key }),
  })
  assert.deepEqual(await runtime.execute('copy', runtime.freeze('objects')), {
    status: 'done', commandId: 'copy', operation: 'copy', count: 1,
  })
})

test('a menu cut and a DOM shortcut each report one localized failure', async () => {
  const runtime = createEditingRuntime({ platform: 'other' })
  const messages = []
  runtime.setOnResult(result => messages.push(editFeedback(result, key => key)))
  runtime.setObjectProvider({
    getState: () => ({ domain: 'symbols', supported: true, writable: true, count: 1 }),
    handlers: { cut() { throw Object.assign(new Error('aborted'), { code: 'aborted' }) } },
  })
  await runtime.execute('cut', runtime.freeze('objects'))
  const listeners = new Map()
  const uninstall = runtime.install({
    addEventListener: (key, fn) => listeners.set(key, fn),
    removeEventListener: key => listeners.delete(key),
  })
  listeners.get('keydown')({ key: 'x', ctrlKey: true, preventDefault() {} })
  await new Promise(resolve => setImmediate(resolve))
  uninstall()
  assert.deepEqual(messages, ['topbar.cutAborted', 'topbar.cutAborted'])
})

test('only object copy reports a count and disabled commands preserve the reason', () => {
  const translate = (key, params) => params ? [key, params] : key
  assert.deepEqual(editFeedback({ status: 'done', operation: 'copy', count: 2 }, translate),
    ['topbar.copiedSymbols', { count: 2 }])
  for (const status of ['done', 'noop']) assert.equal(editFeedback({ status, commandId: 'copy' }, translate), null)
  assert.equal(editFeedback({ status: 'disabled', reason: 'readOnly' }, translate), 'topbar.editReadOnly')
})
