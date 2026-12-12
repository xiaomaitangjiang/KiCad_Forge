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
let SidebarTypeFilter

before(async () => {
  server = await createServer({
    root,
    server: { middlewareMode: true, hmr: false, ws: false },
    appType: 'custom',
    logLevel: 'error',
  })
  ;({ default: SidebarTypeFilter } = await server.ssrLoadModule('/src/components/sidebar/SidebarTypeFilter.tsx'))
})

after(async () => {
  await server?.close()
})

function render(element) {
  return renderToStaticMarkup(React.createElement(I18nextProvider, { i18n }, element))
}

test('SidebarTypeFilter shows standalone unclassified pill and hides section-count when unclassifiedCount > 0', async () => {
  await i18n.changeLanguage('zh')
  const html = render(React.createElement(SidebarTypeFilter, {
    items: [['Resistor', 'Resistor', 5], ['Unknown', 'Unknown', 3]],
    scopeKey: 'pkg-1',
    metadata: new Map(),
    selectedId: '',
    unclassifiedCount: 3,
    onSelect() {},
    onSelectUnclassified() {},
    onClassify() {},
    onOpenTypes() {},
  }))
  assert.match(html, /class="sidebar-unclassified-pill" data-testid="unclassified-count"/)
  assert.match(html, /data-testid="unclassified-count"[^>]*><span>未分类<\/span> <span class="sidebar-unclassified-num">3<\/span><\/button>/)
  assert.doesNotMatch(html, /class="section-count"/)
  assert.match(html, /class="sidebar-heading-btn sidebar-classify attention" data-testid="sidebar-auto-classify"/)
  // Unclassified badge is no longer nested inside the sparkles button
  assert.doesNotMatch(html, /sidebar-classify-badge/)
  assert.match(html, /data-testid="sidebar-open-types"/)
  assert.match(html, /aria-expanded="false"/)
  // Collapsed by default: hint and type list stay hidden until expanded
  assert.doesNotMatch(html, /data-testid="unclassified-hint"/)

  await i18n.changeLanguage('en')
  const enHtml = render(React.createElement(SidebarTypeFilter, {
    items: [['Resistor', 'Resistor', 5], ['Unknown', 'Unknown', 3]],
    scopeKey: 'pkg-1',
    metadata: new Map(),
    selectedId: 'Unknown',
    unclassifiedCount: 3,
    onSelect() {},
    onSelectUnclassified() {},
    onClassify() {},
    onOpenTypes() {},
  }))
  assert.match(enHtml, /class="sidebar-unclassified-pill active" data-testid="unclassified-count"/)
  assert.match(enHtml, /aria-pressed="true"/)
  assert.match(enHtml, /<span>Unclassified<\/span> <span class="sidebar-unclassified-num">3<\/span>/)

  // Custom Unknown display name from metadata is respected in the pill
  const customHtml = render(React.createElement(SidebarTypeFilter, {
    items: [['Unknown', 'Unknown', 3]],
    scopeKey: 'pkg-1',
    metadata: new Map([['Unknown', { id: 'Unknown', name: 'Pending' }]]),
    selectedId: '',
    unclassifiedCount: 3,
    onSelect() {},
    onSelectUnclassified() {},
    onClassify() {},
    onOpenTypes() {},
  }))
  assert.match(customHtml, /<span>Pending<\/span> <span class="sidebar-unclassified-num">3<\/span>/)
  await i18n.changeLanguage('zh')
})

test('SidebarTypeFilter hides pill and restores section-count when unclassifiedCount is 0', () => {
  const html = render(React.createElement(SidebarTypeFilter, {
    items: [['Resistor', 'Resistor', 5]],
    scopeKey: 'pkg-1',
    metadata: new Map(),
    selectedId: '',
    unclassifiedCount: 0,
    onSelect() {},
    onSelectUnclassified() {},
    onClassify() {},
    onOpenTypes() {},
  }))
  assert.match(html, /class="section-count">1<\/span>/)
  assert.match(html, /class="sidebar-heading-btn sidebar-classify" data-testid="sidebar-auto-classify"/)
  assert.doesNotMatch(html, /sidebar-unclassified-pill/)
  assert.doesNotMatch(html, /data-testid="unclassified-count"/)
  assert.doesNotMatch(html, /data-testid="unclassified-hint"/)
})
