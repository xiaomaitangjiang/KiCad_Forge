import test from 'node:test'
import assert from 'node:assert/strict'
import { api } from '../../src/api.ts'
import { createObjectCommands } from '../../src/editing/object-commands.ts'
import { createEditingRuntime } from '../../src/editing/runtime.ts'
import { editFeedback } from '../../src/editing/feedback.ts'
import { createEditWriteCoordinator } from '../../src/editing/write-coordinator.ts'
import { copyText } from '../../src/editing/text-adapter.ts'
import {
  emptySelection, selectionCount, isSelected, selectOnly, toggleSelection,
  extendSelection, selectAllIn, normalizeSelection, removeFromSelection,
} from '../../src/editing/selection-model.ts'

// ---------- Editing Runtime & Context ----------

function runtimeFixture(t) {
  const savedDocument = globalThis.document
  const savedNavigator = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  let clipboard = ''
  let pendingRead = null
  let dialog = null
  const listeners = new Map()
  const doc = {
    activeElement: null,
    addEventListener(type, listener) {
      if (!listeners.has(type)) listeners.set(type, new Set())
      listeners.get(type).add(listener)
    },
    removeEventListener(type, listener) {
      listeners.get(type)?.delete(listener)
    },
    emit(type, event = {}) {
      for (const listener of listeners.get(type) || []) listener(event)
    },
    querySelectorAll: () => (dialog ? [dialog] : []),
    execCommand(command, _show, content) {
      const host = doc.activeElement
      if (!host) return false
      const start = host.selectionStart
      const end = host.selectionEnd
      if (command === 'insertText' || command === 'delete') {
        host.value = host.value.slice(0, start) + (command === 'delete' ? '' : content) + host.value.slice(end)
        return true
      }
      return false
    },
  }
  const input = {
    nodeType: 1,
    tagName: 'INPUT',
    type: 'text',
    isConnected: true,
    isContentEditable: false,
    disabled: false,
    readOnly: false,
    value: 'abcdef',
    selectionStart: 1,
    selectionEnd: 3,
    getClientRects: () => [{}],
    closest: () => null,
    getAttribute: () => null,
    focus() { doc.activeElement = input },
    contains: () => false,
    setSelectionRange(start, end) {
      input.selectionStart = start
      input.selectionEnd = end
    },
    dispatchEvent() { return true },
  }
  globalThis.document = doc
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      clipboard: {
        writeText: async (value) => { clipboard = value },
        readText: () => new Promise((resolve) => { pendingRead = resolve }),
      },
    },
  })
  const runtime = createEditingRuntime({ platform: 'other' })
  runtime.setScopeKey('workspace-A:home')
  input.focus()
  runtime.rememberTextTarget(input)
  t?.after(() => {
    globalThis.document = savedDocument
    if (savedNavigator) Object.defineProperty(globalThis, 'navigator', savedNavigator)
    else delete globalThis.navigator
  })
  return {
    runtime,
    input,
    doc,
    clipboard: () => clipboard,
    setClipboard: (value) => { clipboard = value },
    resolveRead: (value) => {
      assert.equal(typeof pendingRead, 'function')
      pendingRead(value)
    },
    install() {
      runtime.install(doc)
    },
    emitSelectionChange() {
      doc.emit('selectionchange', {})
    },
    openDialog() {
      dialog = { isConnected: true, getClientRects: () => [{}] }
      doc.activeElement = { nodeType: 1, tagName: 'BUTTON', closest: () => null }
    },
  }
}

test('editing runtime: an external host write freezes object commands until it ends', async (t) => {
  const f = runtimeFixture(t)
  let undoCalls = 0
  f.runtime.setObjectProvider({
    getState: () => ({
      domain: 'symbols', count: 1, total: 1, supported: true, writable: true,
      clipboard: { kind: 'kforge-symbols', version: 1, bytes: 10, items: 1 },
      history: { undoable: true, redoable: true },
    }),
    handlers: {
      undo: async () => { undoCalls += 1; return { status: 'done' } },
    },
  })
  const frozen = f.runtime.freeze('objects')
  f.runtime.setExternalBusy(true)
  assert.equal(f.runtime.getState('undo', frozen).reason, 'busy')
  const blocked = await f.runtime.execute('undo', frozen)
  assert.equal(blocked.status, 'disabled')
  assert.equal(undoCalls, 0)
  f.runtime.setExternalBusy(false)
  assert.equal(f.runtime.getState('undo', frozen).disabled, false)
})

test('editing runtime: control copy reads the frozen selection and empty selection rejects without touching clipboard', async (t) => {
  const f = runtimeFixture(t)
  const result = await f.runtime.execute('copy', f.runtime.freeze())
  assert.equal(result.status, 'done')
  assert.equal(f.clipboard(), 'bc')

  f.setClipboard('keep')
  f.input.setSelectionRange(2, 2)
  await assert.rejects(() => copyText(f.input, 'workspace-A:home'), (error) => error.code === 'noSelection')
  assert.equal(f.clipboard(), 'keep')
})

test('editing runtime: select-all keeps an immediately following cut valid', async (t) => {
  const f = runtimeFixture(t)
  f.install()
  const selected = await f.runtime.execute('selectAll', f.runtime.freeze())
  assert.equal(selected.status, 'done')
  assert.equal(f.input.selectionStart, 0)
  assert.equal(f.input.selectionEnd, 6)
  const cutSnapshot = f.runtime.freeze()
  const pending = f.runtime.execute('cut', cutSnapshot)
  f.emitSelectionChange()
  const cut = await pending
  assert.equal(cut.status, 'done')
  assert.equal(f.clipboard(), 'abcdef')
  assert.equal(f.input.value, '')
})

test('editing runtime: a foreground dialog blocks background object cut', async (t) => {
  const f = runtimeFixture(t)
  let cutCalls = 0
  f.runtime.clearTextTarget()
  f.runtime.setObjectProvider({
    getState: () => ({ domain: 'symbols', count: 1, total: 1, supported: true, writable: true }),
    handlers: { cut: async () => { cutCalls += 1; return { status: 'done' } } },
  })
  f.openDialog()
  const result = await f.runtime.execute('cut')
  assert.equal(result.status, 'disabled')
  assert.equal(cutCalls, 0)
})

test('editing runtime: async paste aborts after scope A -> B -> A', async (t) => {
  const f = runtimeFixture(t)
  const before = f.input.value
  const pending = f.runtime.execute('paste', f.runtime.freeze())
  f.runtime.setScopeKey('workspace-B:settings')
  f.runtime.setScopeKey('workspace-A:home')
  f.resolveRead('PASTED')
  await pending
  assert.equal(f.input.value, before)
})

test('editing runtime: async paste aborts after an edit even when the value is restored', async (t) => {
  const f = runtimeFixture(t)
  const before = f.input.value
  const pending = f.runtime.execute('paste', f.runtime.freeze())
  f.input.value = 'changed'
  f.runtime.bumpVersion(f.input)
  f.input.value = before
  f.runtime.bumpVersion(f.input)
  f.resolveRead('PASTED')
  await pending
  assert.equal(f.input.value, before)
})

test('editing runtime: a frozen menu selection is used instead of the current one', async (t) => {
  const f = runtimeFixture(t)
  const frozen = f.runtime.freeze()
  f.input.setSelectionRange(3, 5)
  const result = await f.runtime.execute('copy', frozen)
  assert.ok(result.status !== 'done' || f.clipboard() === 'bc')
})

// ---------- Feedback & Write Coordinator ----------

test('copy returns a completed object result through the menu dispatcher', async (t) => {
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

// ---------- Selection Model ----------

test('selectOnly replaces the whole set and moves the anchor', () => {
  const next = selectOnly('a')
  assert.deepEqual(next, { ids: ['a'], activeId: 'a', anchorId: 'a' })
  assert.equal(selectionCount(next), 1)
  assert.ok(isSelected(next, 'a'))
  assert.ok(!isSelected(next, 'b'))
})

test('toggleSelection adds and removes a uuid without duplicating it', () => {
  let s = selectOnly('a')
  s = toggleSelection(s, 'b')
  assert.deepEqual(s.ids, ['a', 'b'])
  assert.equal(s.activeId, 'b')
  s = toggleSelection(s, 'b')
  assert.deepEqual(s.ids, ['a'])
  assert.equal(s.activeId, 'a')
  s = toggleSelection(s, 'a')
  assert.deepEqual(s.ids, [])
  assert.equal(s.activeId, null)
  assert.deepEqual(toggleSelection(emptySelection(), 'a').ids, ['a'])
})

test('extendSelection selects the ordered range in both directions', () => {
  const order = ['a', 'b', 'c', 'd']
  let s = selectOnly('b')
  s = extendSelection(s, 'd', order)
  assert.deepEqual(s.ids, ['b', 'c', 'd'])
  assert.equal(s.activeId, 'd')
  assert.equal(s.anchorId, 'b')
  const back = extendSelection(s, 'a', order)
  assert.deepEqual(back.ids, ['a', 'b'])
  assert.equal(back.activeId, 'a')
  assert.equal(back.anchorId, 'b')
})

test('extendSelection falls back to single selection when anchor or target is missing', () => {
  const order = ['a', 'b', 'c']
  assert.deepEqual(extendSelection(emptySelection(), 'c', order), selectOnly('c'))
  const stale = { ids: ['x'], activeId: 'x', anchorId: 'x' }
  assert.deepEqual(extendSelection(stale, 'c', order), selectOnly('c'))
  const s = { ids: ['a'], activeId: 'a', anchorId: 'a' }
  assert.deepEqual(extendSelection(s, 'zz', order), selectOnly('zz'))
})

test('selectAllIn uses the loaded order and clears the detail object', () => {
  const s = selectAllIn(['a', 'b', 'c'])
  assert.deepEqual(s, { ids: ['a', 'b', 'c'], activeId: null, anchorId: null })
  assert.deepEqual(selectAllIn(null).ids, [])
})

test('normalizeSelection drops vanished uuids but keeps the set identity when nothing changed', () => {
  const s = { ids: ['a', 'b'], activeId: 'b', anchorId: 'a' }
  assert.equal(normalizeSelection(s, new Set(['a', 'b', 'c'])), s)
  const pruned = normalizeSelection(s, new Set(['b']))
  assert.deepEqual(pruned.ids, ['b'])
  assert.equal(pruned.activeId, 'b')
  assert.equal(pruned.anchorId, 'b')
  const empty = normalizeSelection({ ids: ['a'], activeId: 'a', anchorId: 'a' }, new Set())
  assert.deepEqual(empty, { ids: [], activeId: null, anchorId: null })
})

test('removeFromSelection only removes the deleted object', () => {
  const s = { ids: ['a', 'b', 'c'], activeId: 'b', anchorId: 'a' }
  const next = removeFromSelection(s, 'b')
  assert.deepEqual(next.ids, ['a', 'c'])
  assert.equal(next.activeId, 'c')
  assert.equal(next.anchorId, 'a')
  assert.equal(removeFromSelection(s, 'zz'), s)
})
