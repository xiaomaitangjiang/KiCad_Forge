// 共享类型元数据纯函数（索引/取值/校验/补丁）。
// 界面行为由真实浏览器页 type-management-browser.jsx 验证 —— 这里不镜像组件逻辑。
import test from 'node:test'
import assert from 'node:assert/strict'

import {
  TYPE_ICON_PLACEHOLDER, TYPE_ICON_MAX_BYTES, UNCLASSIFIED_TYPE_ID, buildTypeMap, typeMetaOf, typeIconOf, typeColorOf,
  typeLabelOf, isUnclassifiedTypeId, typeDisplayLabel, mergeUnclassifiedTypeCounts,
  iconByteLength, validateIconInput, normalizeColor, validateColorInput,
  buildTypePatch, patchHasChanges, buildAddPayload,
} from '../../src/lib/typeMetadata.ts'

// ---------------- 共享类型元数据（纯函数） ----------------

const RELAY = { id: 'custom:relay', name: '继电器', icon: '↯', color: '#123456' }

test('buildTypeMap：按稳定 id 建索引，没有 id 的条目进不来', () => {
  const map = buildTypeMap([RELAY, { name: '没有ID' }, null, 'junk'])
  assert.equal(map.size, 1)
  assert.deepEqual(map.get('custom:relay'), RELAY)
  assert.equal(typeMetaOf(map, 'custom:relay').name, '继电器')
  assert.equal(typeMetaOf(map, 'custom:missing'), null)
  assert.equal(typeMetaOf(null, 'custom:relay'), null)
})

test('图标：配置优先，缺失一律共享占位 ○（不按内置名字猜表）', () => {
  const map = buildTypeMap([RELAY, { id: 'custom:plain', name: 'Plain' }])
  assert.equal(typeIconOf(map, 'custom:relay'), '↯')
  assert.equal(typeIconOf(map, 'custom:plain'), TYPE_ICON_PLACEHOLDER)
  assert.equal(typeIconOf(map, 'custom:unregistered'), TYPE_ICON_PLACEHOLDER)
  assert.equal(typeIconOf(null, 'Resistor'), TYPE_ICON_PLACEHOLDER)
})

test('颜色：缺失 = 空串（沿用默认文字颜色），不是写死一个值', () => {
  const map = buildTypeMap([RELAY, { id: 'custom:plain', name: 'Plain' }])
  assert.equal(typeColorOf(map, 'custom:relay'), '#123456')
  assert.equal(typeColorOf(map, 'custom:plain'), '')
  assert.equal(typeColorOf(map, 'custom:unregistered'), '')
})

test('展示名：登记名优先，认不出的历史 ID 原样显示（不改成 Unknown）', () => {
  const map = buildTypeMap([RELAY])
  assert.equal(typeLabelOf(map, 'custom:relay', '旧展示名'), '继电器')
  assert.equal(typeLabelOf(map, 'custom:gone', 'custom:gone'), 'custom:gone')
  assert.equal(typeLabelOf(map, 'custom:gone', ''), 'custom:gone')
  assert.equal(typeLabelOf(map, '', ''), '')
  // 展示名与服务端不一致时以配置为准（改名后界面立刻跟上）
  assert.equal(typeLabelOf(map, 'custom:relay', '继电器-旧'), '继电器')
})

test('图标长度按 UTF-8 字节算：ASCII/中文/emoji 各不相同', () => {
  assert.equal(iconByteLength('abc'), 3)
  assert.equal(iconByteLength('继'), 3)
  assert.equal(iconByteLength('↯'), 3)
  assert.equal(iconByteLength('😀'), 4)
  assert.equal(iconByteLength(''), 0)
  const atLimit = 'x'.repeat(TYPE_ICON_MAX_BYTES)
  assert.equal(validateIconInput(atLimit), null)
  assert.match(validateIconInput(atLimit + 'x'), /64/)
  assert.match(validateIconInput('继'.repeat(22)), /66/)
  assert.equal(validateIconInput(''), null, '空串 = 清空图标，合法')
})

test('颜色规范化：空串合法、#RRGGBB 大小写皆可、其它一律拒绝', () => {
  assert.equal(normalizeColor(''), '')
  assert.equal(normalizeColor('#AABBCC'), '#aabbcc')
  assert.equal(normalizeColor('#aabbcc'), '#aabbcc')
  for (const bad of ['#fff', '#12345', '#1234567', 'red', '123456', '#GGGGGG', '  ']) {
    assert.equal(normalizeColor(bad), null, `${bad} 不是合法颜色`)
    assert.notEqual(validateColorInput(bad), null)
  }
  assert.equal(validateColorInput('#123456'), null)
})

test('补丁只带真正变化的字段：只改名不会擦掉图标/颜色', () => {
  const entry = { id: 'custom:relay', name: '继电器', icon: '↯', color: '#123456' }
  assert.deepEqual(buildTypePatch(entry, { name: '继电器B', icon: '↯', color: '#123456' }),
    { action: 'update', id: 'custom:relay', name: '继电器B' })
  assert.deepEqual(buildTypePatch(entry, { name: '继电器', icon: '⇄', color: '#123456' }),
    { action: 'update', id: 'custom:relay', icon: '⇄' })
  assert.deepEqual(buildTypePatch(entry, { name: '继电器', icon: '↯', color: '#ABCDEF' }),
    { action: 'update', id: 'custom:relay', color: '#abcdef' })
  // 名称提交前 trim，图标/颜色保持原样
  assert.deepEqual(buildTypePatch(entry, { name: '  继电器B  ', icon: ' ↯ ', color: '#123456' }),
    { action: 'update', id: 'custom:relay', name: '继电器B', icon: ' ↯ ' })
})

test('补丁：历史颜色不是合法 #RRGGBB 时，改名不提交颜色也不改色', () => {
  const legacy = { id: 'Legacy', name: 'Legacy', icon: 'x', color: '#fff' }
  const patch = buildTypePatch(legacy, { name: 'Renamed', icon: 'x', color: '#fff' })
  assert.deepEqual(patch, { action: 'update', id: 'Legacy', name: 'Renamed' })
  assert.equal('color' in patch, false)
  // 用户显式换了合法颜色：照常提交
  assert.deepEqual(buildTypePatch(legacy, { name: 'Legacy', icon: 'x', color: '#AABBCC' }).color, '#aabbcc')
  // 用户显式清除：提交空串
  assert.deepEqual(buildTypePatch(legacy, { name: 'Legacy', icon: 'x', color: '' }).color, '')
  // 显式清空图标同样只提交真正变化的字段
  assert.deepEqual(buildTypePatch(legacy, { name: 'Legacy', icon: '', color: '#fff' }),
    { action: 'update', id: 'Legacy', icon: '' })
})

test('没有任何变化时不构造写入补丁', () => {
  const entry = { id: 'custom:relay', name: '继电器', icon: '↯', color: '#123456' }
  const patch = buildTypePatch(entry, { name: '继电器', icon: '↯', color: '#123456' })
  assert.equal(patchHasChanges(patch), false)
  assert.equal(patchHasChanges(buildTypePatch(entry, { name: 'X', icon: '↯', color: '#123456' })), true)
})

test('新增请求体：name/icon/color 都带，身份留给后端生成', () => {
  assert.deepEqual(buildAddPayload({ name: ' 新类型 ', icon: '⇄', color: '#AABBCC' }),
    { action: 'add', name: '新类型', icon: '⇄', color: '#aabbcc' })
  assert.deepEqual(buildAddPayload({ name: 'P' }),
    { action: 'add', name: 'P', icon: '', color: '' })
  // 历史非法颜色不会被当成合法值提交
  assert.deepEqual(buildAddPayload({ name: 'P', color: '#fff' }).color, '')
})

// ---------------- 历史配置的边界（省略 vs 空串、原型键） ----------------

test('索引：__proto__ / constructor / toString 都只是普通 id，不是原型成员', () => {
  const tricky = [
    { id: '__proto__', name: '原型', icon: 'P' },
    { id: 'constructor', name: '构造', icon: 'C' },
    { id: 'toString', name: '字符串', icon: 'T' },
  ]
  const map = buildTypeMap(tricky)
  assert.equal(map.size, 3)
  assert.equal(typeMetaOf(map, '__proto__').name, '原型')
  assert.equal(typeIconOf(map, 'constructor'), 'C')
  assert.equal(typeColorOf(map, 'toString'), '')
  assert.equal(typeLabelOf(map, 'toString', '旧名'), '字符串')
  // 没有登记的键仍然是「没有」：不能从 Object.prototype 上捡到东西
  assert.equal(typeMetaOf(map, 'valueOf'), null)
  assert.equal(typeIconOf(map, 'hasOwnProperty'), TYPE_ICON_PLACEHOLDER)
})

test('历史图标：只改名不动图标，空串与字段缺失都不是「变了」', () => {
  const longIcon = 'x'.repeat(65)                       // 今天写不进去，但历史上已存在
  const entry = { id: 'custom:legacy-icon', name: '旧', icon: longIcon, color: '#123456' }
  const patch = buildTypePatch(entry, { name: '新', icon: longIcon, color: '#123456' })
  assert.deepEqual(patch, { action: 'update', id: 'custom:legacy-icon', name: '新' })
  assert.equal('icon' in patch, false)
  assert.equal('color' in patch, false)
  // 显式清空才提交空串
  assert.equal(buildTypePatch(entry, { name: '旧', icon: '', color: '#123456' }).icon, '')
  // 本来就没有图标/颜色：草稿也是空 → 没有任何变化，不该凭空写一个字段
  const bare = { id: 'custom:bare', name: '裸' }
  assert.deepEqual(buildTypePatch(bare, { name: '裸', icon: '', color: '' }),
    { action: 'update', id: 'custom:bare' })
  assert.equal(patchHasChanges(buildTypePatch(bare, { name: '裸', icon: '', color: '' })), false)
  // 缺图标的条目在界面上就是共享占位，不是「某个内置类型的图标」
  assert.equal(typeIconOf(buildTypeMap([bare]), 'custom:bare'), TYPE_ICON_PLACEHOLDER)
})

test('未分类识别与统一展示名：空串与 Unknown 同源本地化，尊重自定义名，保留历史 ID', () => {
  assert.equal(UNCLASSIFIED_TYPE_ID, 'Unknown')
  assert.equal(isUnclassifiedTypeId(''), true)
  assert.equal(isUnclassifiedTypeId(null), true)
  assert.equal(isUnclassifiedTypeId(undefined), true)
  assert.equal(isUnclassifiedTypeId('Unknown'), true)
  assert.equal(isUnclassifiedTypeId('Resistor'), false)
  assert.equal(isUnclassifiedTypeId('legacy:gone'), false)

  const defaultMap = buildTypeMap([
    { id: 'Unknown', name: 'Unknown', icon: '?' },
    RELAY,
  ])
  assert.equal(typeDisplayLabel(defaultMap, '', '未分类', ''), '未分类')
  assert.equal(typeDisplayLabel(defaultMap, 'Unknown', 'Unclassified', 'Unknown'), 'Unclassified')
  assert.equal(typeDisplayLabel(defaultMap, 'custom:relay', '未分类', '旧名'), '继电器')
  assert.equal(typeDisplayLabel(defaultMap, 'legacy:gone', '未分类', 'legacy:gone'), 'legacy:gone')

  const customUnknownMap = buildTypeMap([{ id: 'Unknown', name: '待分类', icon: '?' }])
  assert.equal(typeDisplayLabel(customUnknownMap, '', '未分类', ''), '待分类')
  assert.equal(typeDisplayLabel(customUnknownMap, 'Unknown', 'Unclassified', 'Unknown'), '待分类')
})

test('mergeUnclassifiedTypeCounts：合并空串与 Unknown 为单一 Unknown 并按数量降序排列', () => {
  assert.deepEqual(mergeUnclassifiedTypeCounts(null), [])
  assert.deepEqual(mergeUnclassifiedTypeCounts([]), [])
  assert.deepEqual(
    mergeUnclassifiedTypeCounts([
      { type_id: '', count: 2 },
      { type_id: 'Resistor', count: 2 },
      { type_id: 'Unknown', count: 1 },
      { type_id: 'legacy:old', count: 1 },
      { type_id: 'ZeroType', count: 0 },
    ]),
    [
      ['Unknown', 'Unknown', 3],
      ['Resistor', 'Resistor', 2],
      ['legacy:old', 'legacy:old', 1],
    ],
  )
})
