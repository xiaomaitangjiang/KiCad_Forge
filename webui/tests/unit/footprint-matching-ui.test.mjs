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
const projectRoot = path.resolve(root, '..')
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
let AutoFootprintMatchModal
let FootprintMatchingRulesModal

before(async () => {
  server = await createServer({
    root,
    server: { middlewareMode: true, hmr: false, ws: false },
    appType: 'custom',
    logLevel: 'error',
  })
  ;({ default: AutoFootprintMatchModal } = await server.ssrLoadModule('/src/components/AutoFootprintMatchModal.tsx'))
  ;({ default: FootprintMatchingRulesModal } = await server.ssrLoadModule('/src/components/FootprintMatchingRulesModal.tsx'))
})

after(async () => {
  await server?.close()
})

function render(element) {
  return renderToStaticMarkup(React.createElement(I18nextProvider, { i18n }, element))
}

test('seed config/footprint_matching.json is valid and packaged in distribution manifests', () => {
  const seed = JSON.parse(fs.readFileSync(path.join(projectRoot, 'config/footprint_matching.json'), 'utf8'))
  assert.equal(seed.schema_version, 1)
  assert.equal(seed.revision, 0)
  assert.ok(Array.isArray(seed.rules) && seed.rules.length >= 5)
  assert.ok(Array.isArray(seed.package_aliases) && seed.package_aliases.length >= 10)
  assert.ok(typeof seed.settings?.min_score === 'number')
  assert.ok(typeof seed.settings?.top_k_per_symbol === 'number')
  for (const key of ['ki_fp_filter', 'rule_match', 'package_token', 'pin_count_exact', 'name_similarity', 'same_component_library']) {
    assert.ok(typeof seed.settings?.weights?.[key] === 'number', `seed.settings.weights.${key} should be numeric`)
  }

  const stagePy = fs.readFileSync(path.join(projectRoot, 'scripts/stage_distribution.py'), 'utf8')
  assert.match(stagePy, /footprint_matching\.json/)
  const nsi = fs.readFileSync(path.join(projectRoot, 'packaging/windows/kiforge.nsi'), 'utf8')
  assert.match(nsi, /footprint_matching\.json/)
})

test('AutoFootprintMatchModal renders scope selector, confidence filter, rules button and apply action', () => {
  const html = render(React.createElement(AutoFootprintMatchModal, {
    packages: [{ id: 'pkg-1', name: 'Workspace' }],
    libraries: [{ id: 'lib-1', name: 'Resistors', component_library_id: 'pkg-1' }],
    activePackageId: 'pkg-1',
    onClose() {},
    onApplied() {},
    onOpenRules() {},
    toastMsg() {},
  }))
  assert.match(html, /自动封装匹配/)
  assert.match(html, /data-testid="fp-match-open-rules"/)
  assert.match(html, /data-testid="fp-match-list"/)
  assert.match(html, /data-testid="fp-match-apply"/)
  assert.match(html, /modal-footer/)
})

test('FootprintMatchingRulesModal renders tabs and save/reload controls in modal and inline center-page modes', () => {
  const modalHtml = render(React.createElement(FootprintMatchingRulesModal, {
    onClose() {},
  }))
  assert.match(modalHtml, /封装匹配规则/)
  assert.match(modalHtml, /data-testid="fp-rules-save"/)
  assert.match(modalHtml, /封装别名/)
  assert.match(modalHtml, /精确特例/)
  assert.match(modalHtml, /fp-rules-modal/)
  assert.doesNotMatch(modalHtml, /data-testid="fp-rules-open-automatch"/)

  const inlineHtml = render(React.createElement(FootprintMatchingRulesModal, {
    inline: true,
    onClose() {},
    onOpenAutoMatch() {},
  }))
  assert.match(inlineHtml, /center-page-surface matching-page fp-rules-page/)
  assert.doesNotMatch(inlineHtml, /modal-overlay/)
  assert.match(inlineHtml, /data-testid="fp-rules-open-automatch"/)
  assert.match(inlineHtml, /自动封装匹配/)
})
