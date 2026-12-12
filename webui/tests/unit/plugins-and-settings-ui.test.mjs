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
const gitManifest = JSON.parse(fs.readFileSync(path.join(projectRoot, 'plugins/git_version/manifest.json'), 'utf8'))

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
let UtilitiesTab
let PluginsPanel
let createSlotHost

before(async () => {
  server = await createServer({
    root,
    server: { middlewareMode: true, hmr: false, ws: false },
    appType: 'custom',
    logLevel: 'error',
  })
  ;({ UtilitiesTab } = await server.ssrLoadModule('/src/components/settings/UtilitiesTab.tsx'))
  ;({ PluginsPanel } = await server.ssrLoadModule('/src/components/settings/PluginsPanel.tsx'))
  ;({ createSlotHost } = await server.ssrLoadModule('/src/plugin-host/slot-host.ts'))
})

after(async () => {
  await server?.close()
})

function render(element) {
  return renderToStaticMarkup(React.createElement(I18nextProvider, { i18n }, element))
}

test('UtilitiesTab exposes compTypes and footprintMatching without duplicate plugins entry', () => {
  const html = render(React.createElement(UtilitiesTab, {
    actions: { busy: false, resetDatabase() {}, importAll() {}, saveWriteId() {} },
    settings: {},
    setSettings() {},
    compLibraries: [],
    loadCompLibraries() {},
    refreshSymbols() {},
    loadLibraries() {},
    loadStatus() {},
    toastMsg() {},
    showConfirm: async () => false,
    onRequestDelete() {},
    dark: false,
    onToggleTheme() {},
    onOpenTool() {},
    onClose() {},
  }))
  assert.match(html, /data-testid="settings-tool-compTypes"/)
  assert.match(html, /data-testid="settings-tool-footprintMatching"/)
  assert.doesNotMatch(html, /data-testid="settings-tool-plugins"/)
})

test('git_version manifest schema declares bilingual titles and enumLabels', () => {
  const props = gitManifest.config?.properties || {}
  for (const key of ['developerMode', 'enablePullRequest', 'defaultRemote', 'prProvider', 'customPrUrlTemplate']) {
    const field = props[key]
    assert.ok(field, `manifest config should define ${key}`)
    assert.ok(typeof field.title_zh === 'string' && field.title_zh.length > 0, `${key}.title_zh`)
    assert.ok(typeof field.title_en === 'string' && field.title_en.length > 0, `${key}.title_en`)
  }
  assert.equal(props.prProvider.enumLabels?.auto?.zh, '自动识别')
  assert.equal(props.prProvider.enumLabels?.auto?.en, 'Auto')
  assert.equal(props.prProvider.enumLabels?.custom?.zh, '自定义')
  assert.equal(props.prProvider.enumLabels?.custom?.en, 'Custom')
})

test('PluginsPanel renders switch ARIA, status pill, and settings entry when schema or custom section exists', () => {
  const host = createSlotHost({ additionalSlots: [{ name: 'settings.section', kind: 'list' }] })
  host.registerShell()
  const customEntry = host.register('settings.section', {
    id: 'demo.custom-settings',
    title: 'Custom Section',
    render: () => React.createElement('div', { 'data-testid': 'custom-section-marker' }, 'Custom'),
  })
  const loader = {
    subscribe: () => () => {},
    getSnapshot: () => [{
      id: 'com.kicad_forge.git_version',
      name: 'Git Version Control',
      version: '1.3.0',
      enabled: true,
      status: 'active',
    }],
    getDescriptor: (id) => (id === 'com.kicad_forge.git_version' ? { id, config: gitManifest.config } : null),
    getSettingsEntry: (id) => (id === 'com.kicad_forge.git_version' ? customEntry : null),
    getConfigApi: () => ({
      getSnapshot: () => ({ developerMode: false, prProvider: 'auto' }),
      subscribe: () => () => {},
      set: async () => {},
    }),
  }

  const html = render(React.createElement(PluginsPanel, {
    plugins: [{
      id: 'com.kicad_forge.git_version',
      name: 'Git Version Control',
      version: '1.2.0',
      enabled: true,
      status: 'loaded',
    }],
    loader,
    host,
    settings: {},
    onTogglePlugin() {},
  }))

  assert.match(html, /data-testid="plugin-card-com\.kicad_forge\.git_version"/)
  assert.match(html, /role="switch"/)
  assert.match(html, /aria-checked="true"/)
  assert.match(html, /data-testid="plugin-open-settings-com\.kicad_forge\.git_version"/)
  assert.match(html, /plugin-status-pill enabled/)
})
