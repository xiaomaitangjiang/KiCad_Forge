import { useWorkbenchStore } from '../../src/stores/workbenchStore.ts'
import test from 'node:test'
import assert from 'node:assert/strict'
import {
  WORKBENCH_DEFAULT_SIZES,
  WORKBENCH_LAYOUT_VERSION,
  WORKBENCH_WORKSPACE_VIEW,
  createDefaultWorkbenchLayout,
  parseWorkbenchLayout,
  resolveWorkbenchLayout,
  serializeWorkbenchLayout,
} from '../../src/workbench/layout.ts'

const defaultLayout = () => createDefaultWorkbenchLayout()

test('default workbench layout keeps all panels in documented ranges', () => {
  assert.deepEqual(defaultLayout(), {
    version: WORKBENCH_LAYOUT_VERSION,
    primarySidebar: { visible: true, width: WORKBENCH_DEFAULT_SIZES.primary, activeViewId: WORKBENCH_WORKSPACE_VIEW },
    auxiliarySidebar: { visible: true, width: WORKBENCH_DEFAULT_SIZES.auxiliary, activeViewId: null },
    bottomPanel: { visible: false, height: WORKBENCH_DEFAULT_SIZES.bottom, activeViewId: 'tasks' },
    center: {
      activeGroupId: 'g1',
      nextId: 2,
      tree: { type: 'group', groupId: 'g1', size: 100 },
      groups: [{ id: 'g1', pages: ['kf:symbols'], active: 'kf:symbols', size: 100 }],
    },
    compactRows: false,
  })
})

test('parseWorkbenchLayout treats absent or blank snapshots as fresh defaults', () => {
  for (const raw of [null, undefined, '', '   ']) {
    const parsed = parseWorkbenchLayout(raw)
    assert.deepEqual(parsed.layout, defaultLayout())
    assert.equal(parsed.recovered, false)
  }
})

test('parseWorkbenchLayout falls back wholly for broken or unknown snapshots', () => {
  const broken = ['{', 'null', '[]', '{"version":2}', '{"version":3}', 'x'.repeat(64 * 1024 + 1)]
  for (const raw of broken) {
    const parsed = parseWorkbenchLayout(raw)
    assert.deepEqual(parsed.layout, defaultLayout(), raw)
    assert.equal(parsed.recovered, true, raw)
  }
})

test('parseWorkbenchLayout accepts a complete version 1 snapshot', () => {
  const raw = JSON.stringify({
    version: 1,
    primarySidebar: { visible: false, width: 333, activeViewId: 'kf:github' },
    auxiliarySidebar: { visible: false, width: 444, activeViewId: 'inspector:detail' },
    bottomPanel: { visible: true, height: 260, activeViewId: 'output' },
  })
  const parsed = parseWorkbenchLayout(raw)
  assert.deepEqual(parsed.layout, {
    version: 2,
    primarySidebar: { visible: false, width: 333, activeViewId: 'kf:github' },
    auxiliarySidebar: { visible: false, width: 444, activeViewId: 'inspector:detail' },
    bottomPanel: { visible: true, height: 260, activeViewId: 'tasks' },
    center: {
      activeGroupId: 'g1',
      nextId: 2,
      tree: { type: 'group', groupId: 'g1', size: 100 },
      groups: [{ id: 'g1', pages: ['kf:symbols'], active: 'kf:symbols', size: 100 }],
    },
    compactRows: false,
  })
  assert.equal(parsed.recovered, false)
})

test('parse and serialize migrate the legacy output bottom view to tasks', () => {
  const parsed = parseWorkbenchLayout(JSON.stringify({
    version: 2,
    primarySidebar: { visible: true, width: 300, activeViewId: 'kf:github' },
    auxiliarySidebar: { visible: true, width: 320, activeViewId: 'inspector:detail' },
    bottomPanel: { visible: true, height: 260, activeViewId: ' output ' },
    center: defaultLayout().center,
  }))
  assert.equal(parsed.recovered, false)
  assert.deepEqual(parsed.layout.bottomPanel, { visible: true, height: 260, activeViewId: 'tasks' })
  assert.equal(parsed.layout.primarySidebar.activeViewId, 'kf:github')
  assert.equal(parsed.layout.auxiliarySidebar.activeViewId, 'inspector:detail')
  assert.deepEqual(parsed.layout.center, defaultLayout().center)

  const saved = serializeWorkbenchLayout(parsed.layout)
  assert.equal(saved.includes('output'), false)
  const savedLayout = JSON.parse(saved)
  assert.equal(savedLayout.bottomPanel.activeViewId, 'tasks')
  const reopened = parseWorkbenchLayout(saved)
  assert.equal(reopened.recovered, false)
  assert.deepEqual(reopened.layout, parsed.layout)
})

test('parseWorkbenchLayout round-trips a version 2 center split and rejects a broken tree', () => {
  const center = {
    activeGroupId: 'g2',
    nextId: 3,
    tree: {
      type: 'split',
      direction: 'row',
      size: 100,
      children: [
        { type: 'group', groupId: 'g1', size: 60 },
        { type: 'group', groupId: 'g2', size: 40 },
      ],
    },
    groups: [
      { id: 'g1', pages: ['kf:symbols', 'kf:settings'], active: 'kf:settings', size: 60 },
      { id: 'g2', pages: ['view:demo'], active: 'view:demo', size: 40 },
    ],
  }
  const base = {
    primarySidebar: { visible: true, width: 280, activeViewId: WORKBENCH_WORKSPACE_VIEW },
    auxiliarySidebar: { visible: true, width: 280, activeViewId: null },
    bottomPanel: { visible: false, height: 220, activeViewId: 'tasks' },
  }
  const parsed = parseWorkbenchLayout(JSON.stringify({ version: 2, ...base, center }))
  assert.equal(parsed.recovered, false)
  assert.deepEqual(parsed.layout.center, center)

  const brokenCenter = JSON.parse(JSON.stringify(center))
  brokenCenter.tree.children[1].groupId = 'g9'
  const broken = parseWorkbenchLayout(JSON.stringify({ version: 2, ...base, center: brokenCenter }))
  assert.equal(broken.recovered, true)
  assert.deepEqual(broken.layout.center, defaultLayout().center)
})

test('parseWorkbenchLayout preserves a closed home in an otherwise valid center', () => {
  const center = {
    activeGroupId: 'g1',
    nextId: 2,
    tree: { type: 'group', groupId: 'g1', size: 100 },
    groups: [{ id: 'g1', pages: [], active: null, size: 100 }],
  }
  const base = {
    primarySidebar: { visible: true, width: 280, activeViewId: WORKBENCH_WORKSPACE_VIEW },
    auxiliarySidebar: { visible: true, width: 280, activeViewId: null },
    bottomPanel: { visible: false, height: 220, activeViewId: 'tasks' },
  }
  const parsed = parseWorkbenchLayout(JSON.stringify({ version: 2, ...base, center }))
  assert.equal(parsed.recovered, false)
  assert.deepEqual(parsed.layout.center, center)
  assert.deepEqual(JSON.parse(serializeWorkbenchLayout(parsed.layout)).center, center)

  const reopened = parseWorkbenchLayout(serializeWorkbenchLayout(createDefaultWorkbenchLayout()))
  assert.equal(reopened.recovered, false)
  assert.deepEqual(reopened.layout.center, defaultLayout().center)
})

test('parseWorkbenchLayout clamps only the broken fields and reports recovery', () => {
  const parsed = parseWorkbenchLayout(JSON.stringify({
    version: 1,
    primarySidebar: { visible: 'yes', width: 900, activeViewId: '  ' },
    auxiliarySidebar: { visible: true, width: 10, activeViewId: 'a'.repeat(129) },
    bottomPanel: { visible: 'true', height: 999, activeViewId: 7 },
  }))
  assert.deepEqual(parsed.layout.primarySidebar, {
    visible: true,
    width: 480,
    activeViewId: WORKBENCH_WORKSPACE_VIEW,
  })
  assert.deepEqual(parsed.layout.auxiliarySidebar, {
    visible: true,
    width: 220,
    activeViewId: null,
  })
  assert.deepEqual(parsed.layout.bottomPanel, {
    visible: false,
    height: 420,
    activeViewId: 'tasks',
  })
  assert.equal(parsed.recovered, true)
})

test('parseWorkbenchLayout accepts null auxiliary view and trims ids', () => {
  const parsed = parseWorkbenchLayout(JSON.stringify({
    version: 1,
    primarySidebar: { activeViewId: '  kf:git  ' },
    auxiliarySidebar: { activeViewId: null },
    bottomPanel: {},
  }))
  assert.equal(parsed.layout.primarySidebar.activeViewId, 'kf:git')
  assert.equal(parsed.layout.auxiliarySidebar.activeViewId, null)
  assert.equal(parsed.recovered, false)
})

test('serializeWorkbenchLayout clamps every dimension and coerces flags', () => {
  const parsed = JSON.parse(serializeWorkbenchLayout({
    primarySidebar: { visible: 0, width: 1, activeViewId: '   ' },
    auxiliarySidebar: { visible: undefined, width: 9999, activeViewId: null },
    bottomPanel: { visible: 'yes', width: 12, height: -1, activeViewId: ' output ' },
  }))
  assert.deepEqual(parsed, {
    version: 2,
    primarySidebar: { visible: true, width: 200, activeViewId: WORKBENCH_WORKSPACE_VIEW },
    auxiliarySidebar: { visible: true, width: 520, activeViewId: null },
    bottomPanel: { visible: false, height: 120, activeViewId: 'tasks' },
    center: {
      activeGroupId: 'g1',
      nextId: 2,
      tree: { type: 'group', groupId: 'g1', size: 100 },
      groups: [{ id: 'g1', pages: ['kf:symbols'], active: 'kf:symbols', size: 100 }],
    },
    compactRows: false,
  })
  assert.equal(serializeWorkbenchLayout(null).includes('"version":2'), true)
  assert.ok(serializeWorkbenchLayout(null).length <= 64 * 1024)
})

test('parseWorkbenchLayout round-trips compactRows and recovers invalid values', () => {
  const valid = parseWorkbenchLayout(JSON.stringify({
    ...defaultLayout(),
    compactRows: true,
  }))
  assert.equal(valid.recovered, false)
  assert.equal(valid.layout.compactRows, true)
  assert.equal(JSON.parse(serializeWorkbenchLayout(valid.layout)).compactRows, true)

  const invalid = parseWorkbenchLayout(JSON.stringify({
    ...defaultLayout(),
    compactRows: 'yes',
  }))
  assert.equal(invalid.recovered, true)
  assert.equal(invalid.layout.compactRows, false)
})

test('resolveWorkbenchLayout keeps 280px sidebars and a 360px center at desktop sizes', () => {
  for (const [width, height] of [[1920, 1080], [1440, 900], [1280, 900]]) {
    const resolved = resolveWorkbenchLayout(defaultLayout(), width, height)
    assert.equal(resolved.primaryVisible, true, String(width))
    assert.equal(resolved.auxiliaryVisible, true, String(width))
    assert.equal(resolved.primaryWidth, 280)
    assert.equal(resolved.auxiliaryWidth, 280)
    assert.equal(resolved.bottomVisible, false)
    assert.ok(resolved.centerMinWidth >= 360)
    assert.deepEqual(resolved.autoCollapsed, { primary: false, auxiliary: false, bottom: false })
  }
})

test('resolveWorkbenchLayout auto-collapses auxiliary before touching primary', () => {
  const resolved = resolveWorkbenchLayout(defaultLayout(), 960, 640)
  assert.equal(resolved.primaryVisible, true)
  assert.equal(resolved.primaryWidth, 280)
  assert.equal(resolved.auxiliaryVisible, false)
  assert.equal(resolved.bottomVisible, false)
  assert.equal(resolved.autoCollapsed.auxiliary, true)
  assert.equal(resolved.autoCollapsed.primary, false)
})

test('resolveWorkbenchLayout shrinks primary width before hiding it', () => {
  const resolved = resolveWorkbenchLayout(defaultLayout(), 640, 800)
  assert.equal(resolved.primaryVisible, true)
  assert.equal(resolved.primaryWidth, 228)
  assert.equal(resolved.auxiliaryVisible, false)
  assert.equal(resolved.autoCollapsed.primary, false)
  assert.equal(resolved.autoCollapsed.auxiliary, true)
})

test('resolveWorkbenchLayout hides primary only when activity bar plus minimum center cannot fit', () => {
  const resolved = resolveWorkbenchLayout(defaultLayout(), 600, 800)
  assert.equal(resolved.primaryVisible, false)
  assert.equal(resolved.auxiliaryVisible, false)
  assert.equal(resolved.autoCollapsed.primary, true)
  assert.equal(resolved.autoCollapsed.auxiliary, true)
})

test('resolveWorkbenchLayout does not mark user-hidden panels as auto-collapsed', () => {
  const layout = defaultLayout()
  layout.primarySidebar.visible = false
  layout.auxiliarySidebar.visible = false
  const resolved = resolveWorkbenchLayout(layout, 1920, 1080)
  assert.equal(resolved.primaryVisible, false)
  assert.equal(resolved.auxiliaryVisible, false)
  assert.deepEqual(resolved.autoCollapsed, { primary: false, auxiliary: false, bottom: false })
})

test('resolveWorkbenchLayout hides bottom panel below the height threshold without mutating layout', () => {
  const layout = defaultLayout()
  layout.bottomPanel.visible = true
  const short = resolveWorkbenchLayout(layout, 1280, 439)
  assert.equal(short.bottomVisible, false)
  assert.equal(short.autoCollapsed.bottom, true)
  assert.equal(layout.bottomPanel.visible, true)
  const tall = resolveWorkbenchLayout(layout, 1280, 900)
  assert.equal(tall.bottomVisible, true)
  assert.equal(tall.bottomHeight, 220)
  assert.equal(tall.autoCollapsed.bottom, false)
})

test('resolveWorkbenchLayout clamps dimensions before fitting them to the viewport', () => {
  const layout = defaultLayout()
  layout.primarySidebar.width = 999
  layout.auxiliarySidebar.width = 1
  layout.bottomPanel.visible = true
  layout.bottomPanel.height = 999
  const resolved = resolveWorkbenchLayout(layout, 1920, 1080)
  assert.equal(resolved.primaryWidth, 480)
  assert.equal(resolved.auxiliaryWidth, 220)
  assert.equal(resolved.bottomHeight, 420)
})

import {
  CENTER_HOME, CENTER_SETTINGS, CENTER_FOOTPRINT_MATCHING, MAX_CENTER_GROUPS, MAX_CENTER_HISTORY, MAX_CENTER_TABS,
  centerNavigationReducer, createCenterNavigation, pageViewId, parseCenterState,
  serializeCenterState, viewPageKey,
} from '../../src/workbench/center-tree.ts'

const select = (state, key) => centerNavigationReducer(state, { type: 'select', key })
const close = (state, key) => centerNavigationReducer(state, { type: 'close', key })
const back = (state) => centerNavigationReducer(state, { type: 'back' })
const prune = (state, viewIds) => centerNavigationReducer(state, { type: 'prune', viewIds })
const split = (state, direction = 'row') => centerNavigationReducer(state, { type: 'split', direction })
const move = (state, key, groupId) => centerNavigationReducer(state, { type: 'move-page', key, groupId })
const activate = (state, groupId) => centerNavigationReducer(state, { type: 'activate-group', groupId })

test('view page keys round-trip without colliding with home', () => {
  assert.equal(viewPageKey('demo.supply'), 'view:demo.supply')
  assert.equal(pageViewId('view:demo.supply'), 'demo.supply')
  assert.equal(viewPageKey(null), CENTER_HOME)
  assert.equal(pageViewId(CENTER_HOME), null)
})

test('select opens one tab per page and records history', () => {
  let state = createCenterNavigation()
  state = select(state, viewPageKey('a'))
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:a'])
  assert.equal(state.active, 'view:a')
  assert.equal(state.index, 1)
  state = select(state, viewPageKey('b'))
  state = select(state, viewPageKey('a'))
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:a', 'view:b'])
  assert.equal(state.index, 3)
  assert.deepEqual(state.history, [CENTER_HOME, 'view:a', 'view:b', 'view:a'])
})

test('selecting the active page does not add history', () => {
  let state = select(createCenterNavigation(), viewPageKey('a'))
  const before = state
  state = select(state, viewPageKey('a'))
  assert.equal(state, before)
})

test('back walks history and stops at the first page', () => {
  let state = select(createCenterNavigation(), viewPageKey('a'))
  state = select(state, viewPageKey('b'))
  state = back(state)
  assert.equal(state.active, 'view:a')
  state = back(state)
  assert.equal(state.active, CENTER_HOME)
  state = back(state)
  assert.equal(state.active, CENTER_HOME)
})

test('closing the active tab returns to its nearest open neighbour', () => {
  let state = select(createCenterNavigation(), viewPageKey('a'))
  state = select(state, viewPageKey('b'))
  state = close(state, viewPageKey('b'))
  assert.equal(state.active, 'view:a')
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:a'])
  assert.equal(state.history.includes(viewPageKey('b')), false)
})

test('closing a background tab keeps the active page', () => {
  let state = select(createCenterNavigation(), viewPageKey('a'))
  state = select(state, viewPageKey('b'))
  state = close(state, viewPageKey('a'))
  assert.equal(state.active, 'view:b')
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:b'])
  assert.equal(state.history.includes(viewPageKey('a')), false)
})

test('closing the home tab leaves one empty group that can reopen it', () => {
  let state = close(createCenterNavigation(), CENTER_HOME)
  assert.deepEqual(state.tabs, [])
  assert.equal(state.active, null)
  assert.equal(state.groups.length, 1)
  assert.deepEqual(state.groups[0].pages, [])
  assert.equal(state.history.length, 0)
  assert.equal(state.index, -1)

  state = select(state, CENTER_HOME)
  assert.deepEqual(state.tabs, [CENTER_HOME])
  assert.equal(state.active, CENTER_HOME)
  assert.equal(state.groups.length, 1)
})

test('reopening home focuses the existing page instead of duplicating it', () => {
  let state = select(createCenterNavigation(), CENTER_SETTINGS)
  state = select(state, CENTER_HOME)
  assert.deepEqual(state.tabs, [CENTER_HOME, CENTER_SETTINGS])
  assert.equal(state.active, CENTER_HOME)

  state = split(state, 'row')
  state = select(state, viewPageKey('a'))
  assert.equal(state.activeGroupId, 'g2')
  state = select(state, CENTER_HOME)
  assert.equal(state.activeGroupId, 'g1')
  assert.equal(state.groups.flatMap(group => group.pages).filter(page => page === CENTER_HOME).length, 1)
})

test('closing the last page of an active secondary group merges into the nearest group', () => {
  let state = split(createCenterNavigation(), 'row')
  state = select(state, CENTER_SETTINGS)
  state = close(state, CENTER_SETTINGS, 'g2')
  assert.equal(state.groups.length, 1)
  assert.equal(state.activeGroupId, 'g1')
  assert.deepEqual(state.tabs, [CENTER_HOME])
})

test('closing home in a non-active group removes only that secondary group', () => {
  let state = split(createCenterNavigation(), 'row')
  state = select(state, CENTER_SETTINGS)
  state = close(state, CENTER_HOME, 'g1')
  assert.equal(state.groups.length, 1)
  assert.equal(state.activeGroupId, 'g2')
  assert.deepEqual(state.tabs, [CENTER_SETTINGS])
})

test('home can move between groups like any other page', () => {
  let state = split(createCenterNavigation(), 'row')
  state = move(state, CENTER_HOME, 'g2')
  assert.equal(state.groups.length, 1)
  assert.equal(state.activeGroupId, 'g2')
  assert.deepEqual(state.tabs, [CENTER_HOME])
})

test('prune keeps a closed home closed', () => {
  let state = close(createCenterNavigation(), CENTER_HOME)
  state = prune(state, [])
  assert.deepEqual(state.tabs, [])
  assert.equal(state.active, null)
})

test('a closed home round-trips through parse and serialize', () => {
  const snapshot = serializeCenterState(close(createCenterNavigation(), CENTER_HOME))
  const parsed = parseCenterState(snapshot)
  assert.equal(parsed.recovered, false)
  assert.deepEqual(parsed.state.tabs, [])
  assert.equal(parsed.state.active, null)
  assert.deepEqual(serializeCenterState(parsed.state), snapshot)
})

test('prune removes withdrawn views and focuses the last open tab when active disappears', () => {
  let state = select(createCenterNavigation(), viewPageKey('a'))
  state = select(state, viewPageKey('b'))
  state = prune(state, ['a'])
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:a'])
  assert.equal(state.active, 'view:a')
  state = prune(state, [])
  assert.deepEqual(state.tabs, [CENTER_HOME])
  assert.equal(state.active, CENTER_HOME)
})

test('open center tabs are bounded while the active page stays', () => {
  let state = createCenterNavigation()
  for (let i = 0; i < MAX_CENTER_TABS + 8; i += 1) state = select(state, viewPageKey(`v${i}`))
  assert.equal(state.tabs.length, MAX_CENTER_TABS)
  assert.equal(state.active, viewPageKey(`v${MAX_CENTER_TABS + 7}`))
  assert.ok(state.tabs.includes(state.active))
  assert.equal(state.tabs.includes(viewPageKey('v0')), false)
  assert.equal(state.tabs.includes(CENTER_HOME), false)
  assert.equal(state.history.every(key => state.tabs.includes(key)), true)
})

test('history is bounded and close keeps index usable', () => {
  let state = createCenterNavigation()
  for (let i = 0; i < MAX_CENTER_TABS - 1; i += 1) state = select(state, viewPageKey(`v${i}`))
  // Cycle open pages so the bounded tab set stays stable while history grows.
  for (let i = 0; i < MAX_CENTER_HISTORY + 12; i += 1) {
    state = select(state, viewPageKey(`v${i % (MAX_CENTER_TABS - 1)}`))
  }
  assert.equal(state.history.length, MAX_CENTER_HISTORY)
  assert.equal(state.index, MAX_CENTER_HISTORY - 1)
  const active = state.active
  state = close(state, active)
  assert.ok(state.index >= 0 && state.index < state.history.length)
  assert.equal(state.active, state.history[state.index])
})
test('split creates an empty active group and pages stay single-instance across groups', () => {
  let state = split(createCenterNavigation(), 'row')
  assert.equal(state.groups.length, 2)
  assert.equal(state.activeGroupId, 'g2')
  assert.deepEqual(state.tabs, [])
  assert.equal(state.tree.type, 'split')
  state = select(state, viewPageKey('a'))
  assert.deepEqual(state.tabs, ['view:a'])
  assert.deepEqual(state.groups[0].pages, [CENTER_HOME])
  state = activate(state, 'g1')
  state = select(state, viewPageKey('a'))
  assert.equal(state.activeGroupId, 'g2')
  assert.deepEqual(state.groups[1].pages, ['view:a'])
  assert.equal(state.groups.flatMap(group => group.pages).filter(page => page === 'view:a').length, 1)
})

test('same-direction splits stay siblings and the group limit is enforced', () => {
  let state = createCenterNavigation()
  for (let i = 0; i < MAX_CENTER_GROUPS + 2; i += 1) state = split(state, 'row')
  assert.equal(state.groups.length, MAX_CENTER_GROUPS)
  assert.equal(state.tree.type, 'split')
  assert.equal(state.tree.children.length, MAX_CENTER_GROUPS)
  assert.equal(state.tree.direction, 'row')
  const total = state.tree.children.reduce((sum, child) => sum + child.size, 0)
  assert.ok(Math.abs(total - 100) < 0.01)
})

test('perpendicular splits nest and the depth limit stops at three splits', () => {
  let state = split(createCenterNavigation(), 'row')
  state = select(state, viewPageKey('a'))
  state = split(state, 'column')
  assert.equal(state.groups.length, 3)
  assert.equal(state.tree.children[1].type, 'split')
  assert.equal(state.tree.children[1].direction, 'column')
  const before = state
  state = split(state, 'row')
  assert.equal(state, before)
})

test('moving the only page out of a group collapses the empty group', () => {
  let state = split(createCenterNavigation(), 'row')
  state = select(state, viewPageKey('a'))
  state = move(state, 'view:a', 'g1')
  assert.equal(state.groups.length, 1)
  assert.equal(state.activeGroupId, 'g1')
  assert.deepEqual(state.tabs, [CENTER_HOME, 'view:a'])
  assert.equal(state.tree.type, 'group')
})

test('serialized center split parses back without losing sizes or active group', () => {
  let state = split(createCenterNavigation(), 'row')
  state = select(state, viewPageKey('a'))
  const snapshot = serializeCenterState(state)
  const parsed = parseCenterState(snapshot)
  assert.equal(parsed.recovered, false)
  assert.deepEqual(serializeCenterState(parsed.state), snapshot)
})

test('pruning after hydrate removes a plugin page that no longer exists', () => {
  const snapshot = serializeCenterState(select(select(createCenterNavigation(), viewPageKey('gone')), viewPageKey('kept')))
  let state = centerNavigationReducer(createCenterNavigation(), { type: 'hydrate', state: snapshot })
  state = prune(state, ['kept'])
  assert.deepEqual(state.groups[0].pages, [CENTER_HOME, viewPageKey('kept')])
  assert.equal(state.active, viewPageKey('kept'))
  assert.equal(state.history.includes(viewPageKey('gone')), false)
})

test('hydrating a serialized snapshot then selecting keeps history usable', () => {
  const snapshot = serializeCenterState(split(createCenterNavigation(), 'row'))
  const hydrated = centerNavigationReducer(createCenterNavigation(), { type: 'hydrate', state: snapshot })
  assert.equal(hydrated.groups.length, 2)
  assert.equal(hydrated.activeGroupId, 'g2')
  assert.deepEqual(hydrated.history, [])
  const next = select(hydrated, CENTER_SETTINGS)
  assert.equal(next.active, CENTER_SETTINGS)
  assert.ok(next.history.includes(CENTER_SETTINGS))
})

test('parseCenterState rejects duplicate pages and missing tree groups', () => {
  const snapshot = serializeCenterState(createCenterNavigation())
  const duplicate = structuredClone(snapshot)
  duplicate.groups[0].pages.push(CENTER_HOME)
  const parsedDuplicate = parseCenterState(duplicate)
  assert.equal(parsedDuplicate.recovered, true)
  assert.deepEqual(parsedDuplicate.state.tabs, [CENTER_HOME])

  const missing = structuredClone(snapshot)
  missing.tree = { type: 'group', groupId: 'g9', size: 100 }
  const parsedMissing = parseCenterState(missing)
  assert.equal(parsedMissing.recovered, true)
  assert.equal(parsedMissing.state.groups.length, 1)
})
test('resizing groups updates the tree so reload keeps the split sizes', () => {
  let state = split(createCenterNavigation(), 'row')
  state = centerNavigationReducer(state, { type: 'resize-groups', sizes: { g1: 30, g2: 70 } })
  assert.equal(state.groups[0].size, 30)
  assert.equal(state.groups[1].size, 70)
  assert.equal(state.tree.children[0].size, 30)
  assert.equal(state.tree.children[1].size, 70)
  const parsed = parseCenterState(serializeCenterState(state))
  assert.equal(parsed.recovered, false)
  assert.equal(parsed.state.groups[1].size, 70)
  assert.equal(parsed.state.tree.children[1].size, 70)
})

test('workbench exposes the complete persisted center snapshot', () => {
  const snapshot = serializeCenterState(useWorkbenchStore.getState().center)
  assert.deepEqual(snapshot, serializeCenterState(createCenterNavigation()))
})

test('built-in footprint matching center page supports select, back, close, prune and persistence', () => {
  let state = select(createCenterNavigation(), CENTER_SETTINGS)
  state = select(state, CENTER_FOOTPRINT_MATCHING)
  assert.equal(state.active, CENTER_FOOTPRINT_MATCHING)
  assert.deepEqual(state.tabs, [CENTER_HOME, CENTER_SETTINGS, CENTER_FOOTPRINT_MATCHING])

  const snapshot = serializeCenterState(state)
  const parsed = parseCenterState(snapshot)
  assert.equal(parsed.recovered, false)
  assert.equal(parsed.state.active, CENTER_FOOTPRINT_MATCHING)
  assert.deepEqual(parsed.state.tabs, [CENTER_HOME, CENTER_SETTINGS, CENTER_FOOTPRINT_MATCHING])

  const pruned = prune(parsed.state, [])
  assert.equal(pruned.active, CENTER_FOOTPRINT_MATCHING)
  assert.ok(pruned.tabs.includes(CENTER_FOOTPRINT_MATCHING))

  const backed = back(state)
  assert.equal(backed.active, CENTER_SETTINGS)

  const closed = close(state, CENTER_FOOTPRINT_MATCHING)
  assert.equal(closed.tabs.includes(CENTER_FOOTPRINT_MATCHING), false)
  assert.equal(closed.active, CENTER_SETTINGS)
})

test('workbench accepts a saved group only on first hydration', t => {
  t.after(() => useWorkbenchStore.getState().resetWorkbench())
  const layout = defaultLayout()
  layout.center = serializeCenterState(split(createCenterNavigation(), 'row'))
  const { hydrate } = useWorkbenchStore.getState()
  hydrate(JSON.stringify(layout))
  hydrate(JSON.stringify(defaultLayout()))
  assert.deepEqual(serializeCenterState(useWorkbenchStore.getState().center), layout.center)
})
