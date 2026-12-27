import test from 'node:test'
import assert from 'node:assert/strict'
import {
  CLIPBOARD_PREFIX, buildEnvelope, serializeEnvelope, parseEnvelope,
  budgetViolation, copyEnvelope, readClipboardText, writeClipboardText,
} from '../../src/editing/clipboard-model.ts'
import { MAX_CLIPBOARD_ITEMS } from '../../src/editing/limits.ts'
import {
  conflictNames, pasteBudgetViolation, pasteItems, pasteRequest, unresolvedConflicts,
} from '../../src/editing/paste-model.ts'
import { COMMIT_PHASES, createCommitSession, isUncertainCommitError } from '../../src/editing/paste-commit.ts'
import {
  blockingMoveConflicts, cutSignature, envelopeMatchesCut,
  moveDirectItems, moveNameConflicts, moveRequest,
} from '../../src/editing/move-model.ts'

// ---------- Clipboard Envelope ----------

const clipItem = (uuid = 'u-1', extra = {}) => ({
  uuid, kf_id: 'kf-' + uuid, name: 'R_' + uuid, library_id: 'lib-1', library_name: 'Lib',
  source_path: 'D:/libs/device.kicad_sym', source_digest: 'abc', dependency: false,
  sexpr: '(symbol "R_' + uuid + '" (property "Reference" "R"))', ...extra,
})

function withClipboard(impl) {
  const previous = globalThis.navigator
  Object.defineProperty(globalThis, 'navigator', { value: { clipboard: impl }, configurable: true })
  return () => Object.defineProperty(globalThis, 'navigator', { value: previous, configurable: true })
}

test('envelope round-trips through the prefixed text payload', () => {
  const envelope = buildEnvelope([clipItem('a'), clipItem('b')], { summary: '2 symbols' })
  const text = serializeEnvelope(envelope)
  assert.ok(text.startsWith(CLIPBOARD_PREFIX))
  const parsed = parseEnvelope(text)
  assert.equal(parsed.kind, 'kforge.symbols')
  assert.equal(parsed.version, 1)
  assert.equal(parsed.items.length, 2)
  assert.equal(parsed.items[0].sexpr, envelope.items[0].sexpr)
  assert.equal(parsed.summary, '2 symbols')
})

test('Windows CRLF line endings before the payload are accepted', () => {
  const envelope = buildEnvelope([clipItem('a')], { summary: '1 symbol' })
  const text = serializeEnvelope(envelope).replace('\n', '\r\n')
  const parsed = parseEnvelope(text)
  assert.equal(parsed.items.length, 1)
  assert.equal(parsed.items[0].sexpr, envelope.items[0].sexpr)
})

test('foreign clipboard text is not treated as symbol data', () => {
  assert.equal(parseEnvelope('plain text'), null)
  assert.equal(parseEnvelope(''), null)
  assert.equal(parseEnvelope(undefined), null)
})

test('broken or incompatible envelopes fail with clipboardFormat', () => {
  assert.throws(() => parseEnvelope(CLIPBOARD_PREFIX + '{'), (error) => error.code === 'clipboardFormat')
  assert.throws(() => parseEnvelope(CLIPBOARD_PREFIX + JSON.stringify({ kind: 'other', version: 1, items: [{}] })),
    (error) => error.code === 'clipboardFormat')
  assert.throws(() => parseEnvelope(CLIPBOARD_PREFIX + JSON.stringify({ kind: 'kforge.symbols', version: 2, items: [{}] })),
    (error) => error.code === 'clipboardFormat')
  assert.throws(() => parseEnvelope(CLIPBOARD_PREFIX + JSON.stringify({ kind: 'kforge.symbols', version: 1, items: [] })),
    (error) => error.code === 'clipboardFormat')
})

test('envelope rejects empty input and item-count overflow', () => {
  assert.throws(() => buildEnvelope([]), (error) => error.code === 'clipboardEmpty')
  const many = Array.from({ length: MAX_CLIPBOARD_ITEMS + 1 }, (_, index) => clipItem('x' + index))
  assert.throws(() => buildEnvelope(many), (error) => error.code === 'clipboardTooLarge' && error.limit === 'items')
})

test('budgetViolation reports byte overflow before writing', async () => {
  const huge = buildEnvelope([clipItem('big', { sexpr: 'x'.repeat(5 * 1024 * 1024) })])
  assert.equal(budgetViolation(huge), 'bytes')
  await assert.rejects(copyEnvelope(huge), (error) => error.code === 'clipboardTooLarge' && error.limit === 'bytes')
})

test('copyEnvelope writes prefixed text through the clipboard API', async () => {
  const writes = []
  const restore = withClipboard({ writeText: async (text) => { writes.push(text) } })
  try {
    await copyEnvelope(buildEnvelope([clipItem('a')]))
    assert.equal(writes.length, 1)
    assert.ok(writes[0].startsWith(CLIPBOARD_PREFIX))
    assert.equal(parseEnvelope(writes[0]).items[0].uuid, 'a')
  } finally {
    restore()
  }
})

test('clipboard failures are classified and never silently succeed', async () => {
  const restoreMissing = withClipboard(undefined)
  try {
    await assert.rejects(writeClipboardText('x'), (error) => error.code === 'clipboardUnavailable')
  } finally {
    restoreMissing()
  }

  const denied = async () => { throw new Error('denied') }
  const restoreDenied = withClipboard({ writeText: denied, readText: denied })
  try {
    await assert.rejects(writeClipboardText('x'), (error) => error.code === 'clipboardDenied')
    await assert.rejects(readClipboardText(), (error) => error.code === 'clipboardDenied')
  } finally {
    restoreDenied()
  }
})

// ---------- Paste Model ----------

test('conflict names accept both plan shapes and stay unique/trimmed', () => {
  assert.deepEqual(conflictNames({ conflicts: [{ name: 'A' }, 'B', { name: ' A ' }, null] }), ['A', 'B', 'A'])
  assert.deepEqual(conflictNames({}), [])
  assert.deepEqual(conflictNames(null), [])
})

test('unresolved conflicts require a non-blank rename', () => {
  assert.deepEqual(unresolvedConflicts(['A', 'B'], { A: 'A2', B: '  ' }), ['B'])
  assert.deepEqual(unresolvedConflicts(['A'], { A: 'A2' }), [])
})

test('paste items keep only host fields and drop empty nodes', () => {
  const items = pasteItems({
    items: [
      { name: ' R1 ', sexpr: '(symbol "R1")', dependency: 0, uuid: 'u', source_path: 'D:/secret', library_id: 'lib' },
      { name: 'Parent', sexpr: '(symbol "Parent")', dependency: true },
      { name: '', sexpr: '(symbol "")' },
      { name: 'NoBody', sexpr: '' },
    ],
  })
  assert.equal(items.length, 2)
  assert.deepEqual(Object.keys(items[0]).sort(), ['dependency', 'name', 'sexpr'])
  assert.equal(items[0].name, 'R1')
  assert.equal(items[0].dependency, false)
  assert.equal(items[1].dependency, true)
})

test('paste request omits digest until the preflight returns one', () => {
  const base = { targetId: 'lib-1', operationId: 'op-1', dryRun: true, renames: {}, items: [] }
  assert.equal('target_digest' in pasteRequest(base), false)
  const commit = pasteRequest({ ...base, dryRun: false, targetDigest: 'abc' })
  assert.equal(commit.dry_run, false)
  assert.equal(commit.target_digest, 'abc')
  assert.equal(commit.target_library_id, 'lib-1')
})

test('paste budget rejects oversized batches before any request', () => {
  const many = Array.from({ length: 201 }, (_, index) => ({ name: 'S' + index, sexpr: '(symbol "S")' }))
  assert.equal(pasteBudgetViolation(many, {}), 'items')
  const huge = [{ name: 'Huge', sexpr: 'x'.repeat(5 * 1024 * 1024) }]
  assert.equal(pasteBudgetViolation(huge, {}), 'bytes')
  assert.equal(pasteBudgetViolation([{ name: 'R', sexpr: '(symbol "R")' }], {}), null)
})

// ---------- Paste Commit Session ----------

function commitBody(operationId = 'op-1') {
  return {
    target_library_id: 'lib-b',
    operation_id: operationId,
    dry_run: false,
    renames: { Alpha: 'Alpha2' },
    items: [{ name: 'Alpha', sexpr: '(symbol "Alpha")', dependency: false }],
  }
}

test('paste commit: success preflights once and commits the frozen request', async () => {
  const calls = []
  const session = createCommitSession({
    preflight: async (body) => { calls.push(['preflight', body]); return { target: { digest: 'D1' }, conflicts: [] } },
    commit: async (body, plan) => { calls.push(['commit', body, plan]); return { ok: true, created: [{ name: 'Alpha2' }] } },
  })
  const started = await session.submit(commitBody())
  assert.equal(started.status, 'preflighted')
  const done = await session.commitPlan()
  assert.equal(done.status, 'committed')
  assert.equal(calls.length, 2)
  assert.equal(calls[1][1].operation_id, 'op-1')
  assert.equal(session.state().phase, COMMIT_PHASES.committed)
})

test('paste commit: a lost reply becomes uncertain and retries the same request', async () => {
  let commitCalls = 0
  let preflightCalls = 0
  let mode = 'lost'
  const session = createCommitSession({
    preflight: async () => { preflightCalls += 1; return { target: { digest: 'D1' }, conflicts: [] } },
    commit: async (body) => {
      commitCalls += 1
      if (mode === 'lost') {
        const error = new Error('Network error')
        error.kind = 'network'
        throw error
      }
      return { ok: true, replayed: true, created: [{ name: body.renames.Alpha }] }
    },
  })
  await session.submit(commitBody())
  const lost = await session.commitPlan()
  assert.equal(lost.status, 'uncertain')
  assert.equal(session.state().canRetry, true)
  mode = 'ok'
  const retried = await session.retry()
  assert.equal(retried.status, 'committed')
  assert.equal(preflightCalls, 1)
  assert.equal(commitCalls, 2)
})

test('paste commit: a deterministic conflict returns to idle and does not expose retry', async () => {
  const session = createCommitSession({
    preflight: async () => ({ target: { digest: 'D1' }, conflicts: [] }),
    commit: async () => {
      const error = new Error('conflict')
      error.kind = 'http'
      error.status = 409
      throw error
    },
  })
  await session.submit(commitBody())
  const failed = await session.commitPlan()
  assert.equal(failed.status, 'failed')
  assert.equal(session.state().phase, COMMIT_PHASES.idle)
  assert.equal(session.state().canRetry, false)
})

test('paste commit: retry refuses to run after success and submit is ignored while busy', async () => {
  let release
  const session = createCommitSession({
    preflight: () => new Promise((resolve) => { release = resolve }),
    commit: async () => ({ ok: true }),
  })
  const first = session.submit(commitBody())
  const second = await session.submit(commitBody('op-2'))
  assert.equal(second.status, 'ignored')
  release({ target: { digest: 'D1' } })
  await first
  await session.commitPlan()
  assert.equal((await session.retry()).status, 'ignored')
})

test('paste commit: request is frozen before preflight', async () => {
  const seen = []
  const session = createCommitSession({
    preflight: async (body) => { seen.push(body); return { target: { digest: 'D1' } } },
    commit: async () => ({ ok: true }),
  })
  const body = commitBody()
  const pending = session.submit(body)
  body.renames.Alpha = 'ChangedLater'
  body.items[0].name = 'ChangedLater'
  await pending
  assert.equal(seen[0].renames.Alpha, 'Alpha2')
  assert.equal(seen[0].items[0].name, 'Alpha')
})

test('paste commit: uncertainty classification covers network and 5xx only', () => {
  assert.equal(isUncertainCommitError({ kind: 'network' }), true)
  assert.equal(isUncertainCommitError({ kind: 'http', status: 503 }), true)
  assert.equal(isUncertainCommitError({ kind: 'http', status: 409 }), false)
  assert.equal(isUncertainCommitError({ kind: 'http', status: 400 }), false)
})

// ---------- Move Model ----------

const moveItem = (uuid, name, extra = {}) => ({
  uuid, name, source_digest: 'digest-' + uuid, dependency: false, sexpr: '(symbol ...)', ...extra,
})

test('cutSignature 忽略依赖项、保留顺序', () => {
  const items = [moveItem('a', 'A'), moveItem('d', 'Parent', { dependency: true }), moveItem('b', 'B')]
  assert.equal(cutSignature(items), 'a\ndigest-a\nA\nb\ndigest-b\nB')
  assert.equal(cutSignature([]), '')
  assert.equal(cutSignature(null), '')
})

test('envelopeMatchesCut 只认完全相同的直接项身份', () => {
  const cut = { items: [moveItem('a', 'A'), moveItem('d', 'Parent', { dependency: true })] }
  const same = { items: [moveItem('d', 'Parent', { dependency: true }), moveItem('a', 'A')] }
  assert.equal(envelopeMatchesCut(same, cut), true)
  assert.equal(envelopeMatchesCut({ items: [moveItem('a', 'A'), moveItem('b', 'B')] }, cut), false)
  const renamed = { items: [moveItem('a', 'A', { name: 'A2' })] }
  assert.equal(envelopeMatchesCut(renamed, cut), false)
  const changedDigest = { items: [moveItem('a', 'A', { source_digest: 'other' })] }
  assert.equal(envelopeMatchesCut(changedDigest, cut), false)
  assert.equal(envelopeMatchesCut(null, cut), false)
  assert.equal(envelopeMatchesCut({ items: [] }, cut), false)
})

test('moveNameConflicts 只收集需要改名的冲突并去重', () => {
  const plan = {
    conflicts: [
      { name: 'A', reason: 'name_conflict' },
      { name: 'A', reason: 'name_conflict' },
      { name: 'B', reason: 'unmoved_derivatives' },
      { name: 'C' },
      'D',
    ],
  }
  assert.deepEqual(moveNameConflicts(plan), ['A', 'C', 'D'])
  assert.deepEqual(moveNameConflicts({}), [])
})

test('blockingMoveConflicts 返回不能靠改名解决的原因', () => {
  const plan = {
    conflicts: [
      { name: 'A', reason: 'name_conflict' },
      { name: 'B', reason: 'missing_parent' },
      { name: 'C', reason: 'already_in_target' },
    ],
  }
  assert.deepEqual(blockingMoveConflicts(plan).map(c => c.reason), ['missing_parent', 'already_in_target'])
})

test('moveDirectItems 只保留直接选中项', () => {
  assert.deepEqual(moveDirectItems([moveItem('a', 'A'), moveItem('p', 'P', { dependency: true })]).map(i => i.uuid), ['a'])
})

test('moveRequest 提交才带目标摘要，预检不带', () => {
  const base = { token: 't', targetId: 'lib', operationId: 'op', renames: { A: 'A2' } }
  const dry = moveRequest({ ...base, dryRun: true, targetDigest: 'abc' })
  assert.deepEqual(dry, {
    token: 't', target_library_id: 'lib', operation_id: 'op', dry_run: true, renames: { A: 'A2' },
  })
  const commit = moveRequest({ ...base, dryRun: false, targetDigest: 'abc' })
  assert.equal(commit.target_digest, 'abc')
  assert.equal(commit.dry_run, false)
  const fresh = moveRequest({ ...base, dryRun: false })
  assert.equal('target_digest' in fresh, false)
})
