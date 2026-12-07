import App from './App.jsx'
import React from 'react'
import { createRoot } from 'react-dom/client'
import * as ReactDOM from 'react-dom'
import * as SDK from '@kiforge/plugin-sdk'
import { SlotCore } from '@deepseek-ai/dsh-client-ui-slots'
import { createSlotHost } from '../src/plugin-host/slot-host.ts'
import { createPluginLoader } from '../src/plugin-host/loader.ts'
import './style.css'

// The identity probes are deliberately installed before any plugin module is
// imported: the QA script compares the plugin's React import with this object.
window.__KF_RUNTIME__ = {
  React,
  ReactDOM,
  SDK,
  SlotCore,
  version: React.version,
}

const host = createSlotHost({
  additionalSlots: [
    { name: 'sidebar.section', kind: 'list' },
    { name: 'sidebar.panel', kind: 'list' },
    { name: 'toolbar.action', kind: 'list' },
    { name: 'card.accessory', kind: 'list' },
    { name: 'inspector.tab', kind: 'keyed' },
    { name: 'contextmenu.item', kind: 'list' },
    { name: 'settings.section', kind: 'list' },
  ],
})
host.registerShell()
const loader = createPluginLoader({ host })

loader.runtimeChecks.reactVersion = React.version

const ready = loader.loadAll({
  filter: (manifest) => !String(manifest.id).startsWith('com.kicad_forge.'),
}).catch((error) => {
  host.diagnostics.push({ code: 'prototype/load-failed', message: error?.message || String(error) })
  return []
})

window.__KF_PROTOTYPE__ = {
  ready,
  host,
  loader,
  errors: host.diagnostics,
  runtimeChecks: loader.runtimeChecks,
  enable: (id) => loader.setEnabled(id, true),
  disable: (id) => loader.setEnabled(id, false),
  counts: () => ({
    root: host.count('root'),
    page: host.count('demo.prototype.page'),
    aux: host.count('demo.prototype.aux'),
    tabs: host.count('demo.supply.tabs'),
  }),
  plugins: () => loader.getSnapshot(),
}

createRoot(document.getElementById('root')).render(React.createElement(App, { host, loader }))
