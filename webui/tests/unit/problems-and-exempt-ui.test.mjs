import test, { before, after } from 'node:test'
import assert from 'node:assert/strict'
import fs from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

import React from 'react'
import { renderToStaticMarkup } from 'react-dom/server'
import { createServer } from 'vite'
import i18n from 'i18next'
import { initReactI18next, I18nextProvider } from 'react-i18next'
import { parseRow } from '../../src/models/symbol-response.ts'

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..')
const zh = JSON.parse(fs.readFileSync(path.join(root, 'src/locales/zh.json'), 'utf8'))
const en = JSON.parse(fs.readFileSync(path.join(root, 'src/locales/en.json'), 'utf8'))

const store = new Map()
globalThis.localStorage = {
  getItem: (key) => (store.has(key) ? store.get(key) : null),
  setItem: (key, value) => store.set(key, String(value)),
  removeItem: (key) => store.delete(key),
  clear: () => store.clear(),
}
if (!globalThis.navigator) {
  Object.defineProperty(globalThis, 'navigator', { value: { language: 'zh-CN' }, configurable: true })
}
globalThis.window = globalThis
globalThis.document = {
  addEventListener() {}, removeEventListener() {},
  documentElement: { dataset: {}, style: {} },
  querySelector: () => null, querySelectorAll: () => [], getElementById: () => null,
}

await i18n.use(initReactI18next).init({
  resources: { zh: { translation: zh }, en: { translation: en } },
  lng: 'zh',
  fallbackLng: 'en',
  interpolation: { escapeValue: false },
  initImmediate: false,
})

let server
let SymbolCardRow
let BottomPanel
let Toolbar

before(async () => {
  server = await createServer({
    root,
    server: { middlewareMode: true, hmr: false, ws: false },
    appType: 'custom',
    logLevel: 'error',
  })
  ;({ default: SymbolCardRow } = await server.ssrLoadModule('/src/components/symbols/SymbolCardRow.tsx'))
  ;({ default: BottomPanel } = await server.ssrLoadModule('/src/workbench/BottomPanel.tsx'))
  ;({ default: Toolbar } = await server.ssrLoadModule('/src/components/Toolbar.tsx'))
})

after(async () => {
  await server?.close()
})

function render(element) {
  return renderToStaticMarkup(React.createElement(I18nextProvider, { i18n }, element))
}

test('parseRow validates is_power and footprint_exempt boolean fields', () => {
  const row = { id: 'pwr-1', name: 'GND', is_power: true, footprint_exempt: true }
  assert.deepEqual(parseRow(row), row)
  assert.throws(() => parseRow({ id: 'pwr-2', is_power: 'yes' }))
  assert.throws(() => parseRow({ id: 'pwr-3', footprint_exempt: 1 }))
})

test('SymbolCardRow renders exempt power symbols with ok status instead of warning', () => {
  const baseProps = {
    index: 0,
    selection: { ids: [], activeId: null, anchorId: null },
    pendingCutIds: new Set(),
    typeMap: new Map(),
    hasLibraryFilter: false,
    libraryNames: { 'lib-1': 'power' },
    workspaceId: 'pkg-1',
    showAccessory: false,
    selectFromEvent() {},
    openContextMenu() {},
    handleRowKeyDown() {},
  }
  const exemptHtml = render(React.createElement(SymbolCardRow, {
    ...baseProps,
    s: {
      id: 'sym-gnd',
      name: 'GND',
      library_id: 'lib-1',
      is_power: true,
      footprint_exempt: true,
      footprint_status: 'unassigned',
      footprint_reason: 'no_reference',
    },
  }))
  assert.match(exemptHtml, /class="symbol-status ok"/)
  assert.match(exemptHtml, /data-testid="symbol-status-sym-gnd"/)
  assert.match(exemptHtml, /data-status="exempt"/)
  assert.match(exemptHtml, /title="无需封装"/)

  const normalHtml = render(React.createElement(SymbolCardRow, {
    ...baseProps,
    s: {
      id: 'sym-r1',
      name: 'R_NoFP',
      library_id: 'lib-1',
      is_power: false,
      footprint_exempt: false,
      footprint_status: 'unassigned',
      footprint_reason: 'no_reference',
    },
  }))
  assert.match(normalHtml, /class="symbol-status warn"/)
  assert.match(normalHtml, /data-status="unassigned"/)
})

test('BottomPanel problems view renders issue type filter chips, recheck action and jumpable rows', () => {
  const html = render(React.createElement(BottomPanel, {
    activeViewId: 'problems',
    problems: [
      {
        id: 'footprint_unassigned:sym-1',
        source: 'R_10k',
        libraryName: 'Resistors',
        severity: 'warning',
        message: "Symbol 'R_10k' has no footprint assigned",
        symbolId: 'sym-1',
        libraryId: 'lib-r',
        componentLibraryId: 'pkg-1',
        issueType: 'footprint_unassigned',
      },
      {
        id: 'model_unassigned:sym-2',
        source: 'C_100n',
        libraryName: 'Capacitors',
        severity: 'warning',
        message: "Symbol 'C_100n' has no 3D model linked",
        symbolId: 'sym-2',
        libraryId: 'lib-c',
        componentLibraryId: 'pkg-1',
        issueType: 'model_unassigned',
      },
      {
        source: 'symbols',
        severity: 'error',
        message: 'Network timeout',
      },
    ],
    totalProblems: 3,
    onSelectProblem() {},
    onRecheckProblems() {},
    onFilterProblemsInList() {},
  }))

  assert.match(html, /data-testid="bottom-problems-toolbar"/)
  assert.match(html, /data-testid="bottom-problem-filter-footprint_unassigned"/)
  assert.match(html, /data-testid="bottom-problem-filter-model_unassigned"/)
  assert.match(html, /data-testid="bottom-problems-recheck"/)
  assert.match(html, /data-testid="bottom-problems-filter-list"/)
  assert.match(html, /data-testid="bottom-problem-jump-sym-1"/)
  assert.match(html, /data-testid="bottom-problem-jump-sym-2"/)
  assert.doesNotMatch(html, /data-testid="bottom-problem-jump-undefined"/)
})

test('Toolbar renders all backend-supported status issue filter options with unified kf-select class', () => {
  const html = render(React.createElement(Toolbar, {
    status: {},
    search: '',
    setSearch() {},
    loadSymbols() {},
    onSelectType() {},
    onSelectIssueType() {},
    onSortByChange() {},
  }))
  assert.match(html, /class="kf-select toolbar-select" data-testid="toolbar-issue-filter"/)
  for (const code of [
    'ok', 'any', 'footprint_any', 'model_any',
    'footprint_unassigned', 'footprint_not_found', 'footprint_ambiguous', 'footprint_stale', 'footprint_check_failed',
    'model_unassigned', 'model_stale', 'model_check_failed',
  ]) {
    assert.match(html, new RegExp(`value="${code}"`), `Toolbar status filter should contain ${code}`)
  }
})
