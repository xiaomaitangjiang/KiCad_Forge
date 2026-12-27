import test from 'node:test'
import assert from 'node:assert/strict'

import {
  normalizeLcscId, createRequestGuard, pluginOutcome, parseAnalyzeResult, sanitizeCandidates,
  validateTargetLibrary, targetSnapshot, sameTarget,
  candidateIdentity, candidateSelectable, candidateAvailable, candidateChoice,
  buildImportBody, newOperationId, formatScore, refreshOutcome,
  parseSymbolLibraries, normalizeSymbolLibraryName, validateSymbolLibraryChoice, symbolLibraryPath,
} from '../../../plugins/lcsc_import/frontend/src/lcscImport.ts'
import {
  reuseChoice, isChosen, choiceLabel, withFootprintChoice,
} from '../../../plugins/lcsc_import/frontend/src/footprintChoice.ts'

// ---------- 编号规范化 ----------
test('编号规范化：纯数字补 C、大写、去首尾空白', () => {
  assert.deepEqual(normalizeLcscId('37593'), { ok: true, value: 'C37593' })
  assert.deepEqual(normalizeLcscId('  c37593 '), { ok: true, value: 'C37593' })
  assert.deepEqual(normalizeLcscId('C37593'), { ok: true, value: 'C37593' })
})

test('编号规范化：空与非法输入分别给出原因', () => {
  assert.equal(normalizeLcscId('   ').reason, 'empty')
  assert.equal(normalizeLcscId('').reason, 'empty')
  assert.equal(normalizeLcscId('C12A3').ok, false)
  assert.equal(normalizeLcscId('../etc/passwd').ok, false)
  assert.equal(normalizeLcscId('C').ok, false)
  assert.equal(normalizeLcscId(null).ok, false)
})

// ---------- 请求会话 / 版本 ----------
test('guard：新请求让旧 token 失效，旧 finally 不能动新请求的状态', () => {
  const guard = createRequestGuard()
  const first = guard.begin()
  assert.equal(guard.isCurrent(first), true, 'fresh token is current')

  const second = guard.begin()
  assert.equal(guard.isCurrent(first), false, 'starting a new lookup invalidates the old one')
  assert.equal(guard.isCurrent(second), true)
})

test('guard：改编号/关闭（invalidate）之后在途响应与 finally 全部作废', () => {
  const guard = createRequestGuard()
  const token = guard.begin()
  guard.invalidate()
  assert.equal(guard.isCurrent(token), false, 'invalidated session drops in-flight tokens')

  const next = guard.begin()
  assert.equal(guard.isCurrent(next), true)
  assert.equal(guard.isCurrent(token), false)
})

test('guard：旧请求先返回也不算当前，新请求仍处于 pending', () => {
  const guard = createRequestGuard()
  const oldToken = guard.begin()
  const newToken = guard.begin()
  assert.equal(guard.isCurrent(oldToken), false)
  assert.equal(guard.isCurrent(newToken), true)
  assert.equal(guard.isCurrent(undefined), false)
})

test('guard：同一 token 被重复使用时不会互相冒充', () => {
  const guard = createRequestGuard()
  const guardB = createRequestGuard()
  const token = guard.begin()
  assert.equal(guardB.isCurrent(token), false, 'tokens are scoped to their own guard')
})

// ---------- 插件返回包装与候选解析 ----------
test('插件包装：外层失败、内层失败都算失败，具体错误优先内层', () => {
  const failures = [
    [null, 'Invalid plugin response'],
    [{ ok: false, error: 'http 500' }, 'http 500'],
    [{ ok: true, plugin_result: { ok: false, error: 'conversion failed' } }, 'conversion failed'],
    [{ ok: false, plugin_result: { ok: false, error: 'download conversion reason' } }, 'download conversion reason'],
    [{ ok: false }, 'Plugin request failed'],
    [{ ok: false, plugin_result: { ok: false } }, 'Plugin request failed'],
  ]
  for (const [response, error] of failures) {
    assert.deepEqual(pluginOutcome(response), { ok: false, error })
  }
  assert.equal(pluginOutcome({ ok: true, plugin_result: { ok: true, candidates: [] } }).ok, true)
})

test('候选清洗：null/数字/数组等损坏元素被剔除并计数，合法候选全部保留', () => {
  const valid = { id: 'u1', name: 'SOT-223' }
  const sanitized = sanitizeCandidates([valid, null, 42, 'x', [], { footprint_id: 'u2' }])
  assert.equal(sanitized.ok, true)
  assert.deepEqual(sanitized.items, [valid, { footprint_id: 'u2' }])
  assert.equal(sanitized.dropped, 4)

  assert.deepEqual(sanitizeCandidates(null), { ok: false, items: [], dropped: 0 })
  assert.deepEqual(sanitizeCandidates({ id: 'u1' }), { ok: false, items: [], dropped: 0 })
  assert.deepEqual(sanitizeCandidates([]), { ok: true, items: [], dropped: 0 })
})

test('analyze 结果：损坏候选不会打崩解析，完整保留合法候选顺序', () => {
  const parsed = parseAnalyzeResult({
    ok: true,
    plugin_result: {
      ok: true, lcsc_id: 'C37593', footprint_name: 'SOT-223',
      candidates: [{ id: 'u1', name: 'OK' }, null, 7],
    },
  })
  assert.equal(parsed.ok, true)
  assert.deepEqual(parsed.data.candidates, [{ id: 'u1', name: 'OK' }])
  assert.equal(parsed.data.droppedCandidates, 2)

  const candidates = [
    { id: 'u2', library: 'b', name: 'B', score: 0.4, pad_count: 6 },
    { id: 'u1', library: 'a', name: 'A', score: 0.9, pad_count: 3 },
  ]
  const ordered = parseAnalyzeResult({
    ok: true,
    plugin_result: {
      ok: true, lcsc_id: 'C37593', symbol_names: ['AMS1117-3.3'],
      footprint_name: 'SOT-223', model_name: 'SOT-223', candidates,
    },
  })
  assert.equal(ordered.ok, true)
  assert.deepEqual(ordered.data.candidates, candidates, 'order and content preserved')
  assert.equal(ordered.data.footprintName, 'SOT-223')

  const failed = parseAnalyzeResult({ ok: true, plugin_result: { ok: false, error: 'no such part' } })
  assert.equal(failed.ok, false)
  assert.equal(failed.error, 'no such part')
  assert.equal(parseAnalyzeResult({ ok: true, plugin_result: { ok: true } }).ok, false,
    'a response without candidates/footprint is not a usable analysis')
})

// ---------- 目标元件库校验 ----------
const okLib = {
  id: 'pkg-1', name: '主元件库', symbol_path: 'D:\\libs\\sym', footprint_path: 'D:\\libs\\fp',
  model_3d_path: '', enabled: true, sort_order: 0, locked: false, is_protected: false,
}

test('目标校验：可写包通过，锁定/保护/停用/缺路径逐项给出原因', () => {
  assert.deepEqual(validateTargetLibrary(okLib), { ok: true, reason: '' })
  assert.equal(validateTargetLibrary(null).reason, 'missing')
  assert.equal(validateTargetLibrary({ name: 'x' }).reason, 'missing')
  assert.equal(validateTargetLibrary({ ...okLib, enabled: false }).reason, 'disabled')
  assert.equal(validateTargetLibrary({ ...okLib, locked: true }).reason, 'locked')
  assert.equal(validateTargetLibrary({ ...okLib, is_protected: true }).reason, 'protected')
  assert.equal(validateTargetLibrary({ ...okLib, symbol_path: '' }).reason, 'paths')
  assert.equal(validateTargetLibrary({ ...okLib, footprint_path: '   ' }).reason, 'paths')
})

test('目标快照：名称/路径/保护状态任一变化都必须重新确认', () => {
  const snapshot = targetSnapshot(okLib)
  assert.equal(sameTarget(snapshot, targetSnapshot({ ...okLib })), true)
  for (const changed of [
    { ...okLib, name: '改名' },
    { ...okLib, symbol_path: 'E:\\other' },
    { ...okLib, footprint_path: 'E:\\other' },
    { ...okLib, locked: true },
    { ...okLib, is_protected: true },
    { ...okLib, enabled: false },
  ]) {
    assert.equal(sameTarget(snapshot, targetSnapshot(changed)), false,
      `change must invalidate the confirmation: ${JSON.stringify(changed)}`)
  }
  assert.equal(sameTarget(snapshot, null), false)
})

// ---------- 候选身份与复用封装选择 ----------
test('候选身份：id 与 footprint_id 别名等价，其它字段不冒充身份', () => {
  assert.equal(candidateIdentity({ id: 'u1' }), 'u1')
  assert.equal(candidateIdentity({ footprint_id: 'u2' }), 'u2')
  assert.equal(candidateIdentity({ id: 'u1', footprint_id: 'u2' }), 'u1', 'id wins when both exist')
  assert.equal(candidateIdentity({ library: 'main', name: 'SOT-223' }), '')
  assert.equal(candidateIdentity(null), '')
})

test('候选选择与可用性：仅 available 且具 UUID 的候选可选，失效候选保留身份但不可选', () => {
  const aliased = { footprint_id: 'u9', library: 'main', name: 'SOT-223', footprint_status: 'available' }
  assert.equal(candidateSelectable(aliased), true)
  const choice = candidateChoice(aliased)
  assert.equal(choice.mode, 'reuse')
  assert.equal(choice.id, 'u9', 'identity is carried into the choice, not dropped')

  assert.equal(candidateSelectable({ library: 'main', name: 'SOT-223' }), false)
  assert.equal(candidateChoice({ library: 'main', name: 'SOT-223' }), null)

  const id = 'aaaaaaaa-1111-4111-8111-111111111111'
  assert.equal(candidateSelectable({ id, library: 'main', name: 'P1' }), false)
  assert.equal(candidateAvailable({ id, library: 'main', name: 'P1' }), false)
  for (const status of ['stale', 'ambiguous', 'not_found', 'check_failed', 'unassigned']) {
    assert.equal(candidateSelectable({ id, footprint_status: status }), false, status)
  }
  assert.equal(candidateSelectable({ id, has_footprint: true, has_3d_model: true }), false)
  assert.equal(candidateSelectable({ id, footprint_status: 'available' }), true)
  assert.equal(candidateChoice({ id, footprint_status: 'available' }).id, id)

  const stale = { id: 'u10', footprint_status: 'stale', footprint_reason: 'missing_file' }
  assert.equal(candidateSelectable(stale), false)
  assert.equal(candidateChoice(stale).id, 'u10')
})

const sameNameA = { id: 'uuid-a', library: 'Pkg', name: 'SOT-23', pad_count: 3 }
const sameNameB = { id: 'uuid-b', library: 'Pkg', name: 'SOT-23', pad_count: 6 }

test('复用封装选择：同库同名靠 id 区分，旧选择兼容按库名/名称比较', () => {
  const choiceA = reuseChoice(sameNameA)
  assert.equal(choiceA.mode, 'reuse')
  assert.equal(choiceA.id, 'uuid-a')
  assert.equal(choiceLabel(choiceA), 'Pkg:SOT-23')
  assert.equal(isChosen(choiceA, sameNameA), true)
  assert.equal(isChosen(choiceA, sameNameB), false)

  const choiceB = reuseChoice(sameNameB)
  assert.equal(isChosen(choiceB, sameNameB), true)
  assert.equal(isChosen(choiceB, sameNameA), false)

  assert.equal(isChosen(null, sameNameA), false)
  assert.equal(isChosen({ mode: 'new' }, sameNameA), false)

  const legacy = { mode: 'reuse', library: 'Pkg', name: 'SOT-23' }
  assert.equal(isChosen(legacy, sameNameA), true)
  assert.equal(isChosen(legacy, { id: 'uuid-c', library: 'Other', name: 'SOT-23' }), false)
})

test('withFootprintChoice：复用带 footprint_id、新建清旧 id、旧选择不伪造 id', () => {
  const bodyReuse = withFootprintChoice({ action: 'import', lcsc_id: 'C123' }, reuseChoice(sameNameA))
  assert.equal(bodyReuse.footprint_id, 'uuid-a')
  assert.equal(bodyReuse.footprint_choice.id, 'uuid-a')
  assert.equal(bodyReuse.lcsc_id, 'C123')

  const bodyNew = withFootprintChoice({ action: 'import', footprint_id: 'stale' }, { mode: 'new' })
  assert.equal(bodyNew.footprint_choice.mode, 'new')
  assert.equal('footprint_id' in bodyNew, false)

  const bodyLegacy = withFootprintChoice({ action: 'import', footprint_id: 'stale' },
    { mode: 'reuse', library: 'Pkg', name: 'SOT-23' })
  assert.equal(bodyLegacy.footprint_id, undefined)
  assert.equal(bodyLegacy.footprint_choice.library, 'Pkg')
  assert.equal(bodyLegacy.footprint_choice.name, 'SOT-23')
})

// ---------- 符号子库与提交体 ----------
test('符号子库：空列表与损坏响应严格区分，嵌套同名路径保留身份', () => {
  assert.deepEqual(parseSymbolLibraries({ ok: true, libraries: [], can_create: true }),
    { ok: true, libraries: [], canCreate: true })
  for (const response of [null, [], {}, { ok: true, libraries: [] },
    { ok: false, libraries: [], can_create: true },
    { ok: true, libraries: [{ name: 'Device', path: '../Device.kicad_sym' }], can_create: true }])
    assert.equal(parseSymbolLibraries(response).ok, false)
  const libraries = [{ name: 'Device', path: 'a/Device.kicad_sym', id: 'a' },
    { name: 'Device', path: 'b/Device.kicad_sym', id: 'b' }]
  assert.deepEqual(parseSymbolLibraries({ ok: true, libraries, can_create: false }).libraries, libraries)
  assert.equal(parseSymbolLibraries({ ok: true, can_create: true,
    libraries: [{ name: 'Mixed', path: 'Mixed.KICAD_SYM' }] }).ok, true)
})

test('符号子库：新名称只接受单文件名，单次去尾缀并检查根目录同名', () => {
  assert.deepEqual(normalizeSymbolLibraryName(' Switches.kicad_sym '), { ok: true, name: 'Switches' })
  assert.deepEqual(normalizeSymbolLibraryName(' Mixed.KICAD_SYM '), { ok: true, name: 'Mixed' })
  for (const value of ['', '../Device', 'a/Device', 'a\\Device', 'CON', 'a.kicad_sym.kicad_sym', 'a.KICAD_SYM.kicad_sym', 'x.',
    `x${String.fromCodePoint(127)}`, '元'.repeat(82)])
    assert.equal(normalizeSymbolLibraryName(value).ok, false, value)
  assert.equal(normalizeSymbolLibraryName('元'.repeat(81)).ok, true, '253 UTF8 bytes including extension fits')
  const catalog = parseSymbolLibraries({ ok: true, can_create: true,
    libraries: [{ name: 'Device', path: 'Device.kicad_sym' }, { name: 'Device', path: 'nested/Device.kicad_sym' }] })
  assert.equal(validateSymbolLibraryChoice(null, catalog).ok, false)
  assert.equal(validateSymbolLibraryChoice({ mode: 'existing', path: 'nested/Device.kicad_sym' }, catalog).ok, true)
  assert.equal(validateSymbolLibraryChoice({ mode: 'existing', path: 'missing.kicad_sym' }, catalog).reason, 'gone')
  assert.equal(validateSymbolLibraryChoice({ mode: 'new', name: 'Device' }, catalog).reason, 'exists')
  assert.equal(validateSymbolLibraryChoice({ mode: 'new', name: 'Device' }, catalog, { replay: true }).ok, true)
  assert.equal(validateSymbolLibraryChoice({ mode: 'new', name: 'Switches' }, { ...catalog, canCreate: false }).reason, 'cannotCreate')
  assert.equal(symbolLibraryPath({ mode: 'new', name: 'Switches' }), 'Switches.kicad_sym')
})

test('提交体：显式子库选择、复用 UUID、新建清旧 id、操作 ID 与相似度显示', () => {
  for (const symbolLibraryChoice of [{ mode: 'existing', path: 'nested/Device.kicad_sym' }, { mode: 'new', name: 'Switches' }]) {
    const body = buildImportBody({ lcscId: 'C1', targetComponentLibraryId: 'p', choice: { mode: 'new' }, symbolLibraryChoice })
    assert.deepEqual(body.symbol_library_choice, symbolLibraryChoice)
    assert.equal('target_library_id' in body, false)
  }
  assert.equal('symbol_library_choice' in buildImportBody({ lcscId: 'C1', targetComponentLibraryId: 'p', choice: { mode: 'new' } }), false)

  const reuseBody = buildImportBody({
    lcscId: 'C37593', targetComponentLibraryId: 'pkg-1',
    choice: candidateChoice({ footprint_id: 'u9', library: 'main', name: 'SOT-223' }),
    operationId: 'lcsc-op-1',
  })
  assert.equal(reuseBody.action, 'import')
  assert.equal(reuseBody.lcsc_id, 'C37593')
  assert.equal(reuseBody.target_component_library_id, 'pkg-1')
  assert.equal(reuseBody.footprint_id, 'u9')
  assert.deepEqual(reuseBody.footprint_choice, { mode: 'reuse', id: 'u9', library: 'main', name: 'SOT-223' })
  assert.equal('target_library' in reuseBody, false)
  assert.equal('target_library_id' in reuseBody, false)
  assert.equal('target_library_path' in reuseBody, false)
  assert.equal(reuseBody.operation_id, 'lcsc-op-1')

  const newBody = buildImportBody({
    lcscId: 'C37593', targetComponentLibraryId: 'pkg-1',
    choice: { mode: 'new' }, operationId: 'lcsc-op-2',
  })
  assert.deepEqual(newBody.footprint_choice, { mode: 'new' })
  assert.equal('footprint_id' in newBody, false)

  const a = newOperationId()
  const b = newOperationId()
  assert.match(a, /^lcsc-[A-Za-z0-9_-]+$/)
  assert.ok(a.length <= 64)
  assert.notEqual(a, b)

  assert.equal(formatScore(0.94), '94%')
  assert.equal(formatScore(1), '100%')
  assert.equal(formatScore(87), '87%')
  assert.equal(formatScore('n/a'), '')
})

// ---------- 导入后的刷新结果 ----------
test('刷新结果：null 与畸形形状判失败，合法数组/状态对象判成功', () => {
  assert.equal(refreshOutcome('symbols', null).ok, false)
  assert.equal(refreshOutcome('libraries', null).ok, false)
  assert.equal(refreshOutcome('status', null).ok, false)
  assert.equal(refreshOutcome('symbols', null).reason, 'symbols')
  assert.equal(refreshOutcome('libraries', null).reason, 'libraries')
  assert.equal(refreshOutcome('status', null).reason, 'status')

  assert.equal(refreshOutcome('symbols', undefined).ok, false)
  assert.equal(refreshOutcome('libraries', {}).ok, false)
  assert.equal(refreshOutcome('status', []).ok, false)
  assert.equal(refreshOutcome('status', 'ok').ok, false)

  assert.equal(refreshOutcome('symbols', []).ok, true)
  assert.equal(refreshOutcome('symbols', [{ id: 's1' }]).ok, true)
  assert.equal(refreshOutcome('libraries', []).ok, true)
  assert.equal(refreshOutcome('status', { symbols: 0, footprints: 0 }).ok, true)
})
