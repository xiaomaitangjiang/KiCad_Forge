import { test, before, after } from 'node:test'
import assert from 'node:assert/strict'
import { fileURLToPath } from 'node:url'
import { createServer } from 'vite'
import React from 'react'
import { renderToStaticMarkup } from 'react-dom/server'

const symbol = { id: 'symbol-1', name: 'Part', footprint_status: 'available', model_status: 'available' }
const fixture = { menu: null, slots: [] }
let server, SymbolTable

before(async () => {
  globalThis.__kfSymbolSlotTest = fixture
  server = await createServer({
    root: fileURLToPath(new URL('../../', import.meta.url)),
    server: { middlewareMode: true, hmr: false, ws: false },
    plugins: [{
      name: 'symbol-table-slot-fixture', enforce: 'pre',
      transform(source, id) {
        if (id.endsWith('/SymbolTable.tsx')) {
          return source.replace('useState<Menu | null>(null)', 'useState<Menu | null>(globalThis.__kfSymbolSlotTest.menu)')
        }
      },
      resolveId(source, importer) {
        if (!importer?.includes('/src/components/')) return
        if (/\/PluginSlot(?:\.tsx)?$/.test(source) || /\/usePluginEntries(?:\.ts)?$/.test(source)) return '\0fixture:slots'
      },
      load(id) {
        if (id === '\0fixture:slots') return `
          export const usePluginEntries = () => [{}]
          export function PluginEntries(props) { globalThis.__kfSymbolSlotTest.slots.push(props); return null }
          export const PluginSlot = PluginEntries
        `
      },
    }],
  })
  ;({ default: SymbolTable } = await server.ssrLoadModule('/src/components/SymbolTable.tsx'))
})
after(async () => { await server?.close(); delete globalThis.__kfSymbolSlotTest })

function renderSymbolTable(workspaceId, menu = { x: 12, y: 24, symbol }) {
  fixture.menu = menu
  fixture.slots = []
  const html = renderToStaticMarkup(React.createElement(SymbolTable, {
    symbols: [symbol], selection: { ids: [], activeId: null, anchorId: null }, onSelect() {},
    typeMap: new Map(), workspaceId,
  }))
  return { html, slots: fixture.slots }
}

for (const workspaceId of ['workspace-1', '']) {
  test(`symbol context menu supplies the complete public owner contract (${workspaceId || 'no workspace'})`, async () => {
    const { slots } = await renderSymbolTable(workspaceId)
    const menu = slots.find(entry => entry.slot === 'contextmenu.item')
    const accessory = slots.find(entry => entry.slot === 'card.accessory')
    assert.deepEqual(accessory?.ownerProps, { workspaceId: workspaceId || null, symbol, symbolId: symbol.id, selected: false })
    assert.ok(menu, 'the open context menu must render plugin entries')
    assert.equal(menu.ownerProps.workspaceId, workspaceId || null)
    assert.equal(menu.ownerProps.targetKind, 'symbol')
    assert.equal(menu.ownerProps.symbolId, 'symbol-1')
    assert.equal(menu.ownerProps.target.id, 'symbol-1')
  })
}

test('blank-area context menu keeps the edit commands but renders no plugin entries', async () => {
  const { slots, html } = await renderSymbolTable('workspace-1', { x: 8, y: 16, symbol: null })
  const entries = slots.filter(entry => entry.slot === 'contextmenu.item')
  assert.deepEqual(entries, [], 'a blank-area menu has no symbol target, so no plugin slot may render')
  const items = html.match(/role="menuitem"/g) || []
  assert.ok(items.length >= 6, `the blank-area menu still lists the edit commands, got ${items.length}`)
})
