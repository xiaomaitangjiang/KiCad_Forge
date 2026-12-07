import { mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs'
import path from 'node:path'
import { DatabaseSync } from 'node:sqlite'
import { check, requireOptIn, runAppFixture } from '../support/plugin-e2e-harness.mjs'

if (requireOptIn('KFORGE_E2E_STARTUP_TABLE')) {
  await runAppFixture('startup-symbol-table', async ({ root, launch, stop, json, waitFor, results }) => {
    const source = path.join(root, 'fixture-symbols')
    mkdirSync(source)
    const setup = await launch()
    const added = await json(`${setup.origin}/api/component-libraries`, {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action: 'add', name: 'Startup fixture', symbol_path: source }),
    })
    check(added.ok, 'fixture package registration failed')
    await json(`${setup.origin}/api/config`, {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ active_component_library: added.library.id }),
    })
    const shell = cdp => cdp.eval(`(() => {
      const node = document.querySelector('.symbol-table-shell');
      if (!node) return null;
      const style = getComputedStyle(node);
      return { border: parseFloat(style.borderTopWidth), color: style.borderTopColor,
        hasRows: Boolean(node.querySelector('[data-symbol-id]')), hasHeader: Boolean(node.querySelector('.symbol-list-head')),
        overflow: document.documentElement.scrollWidth > innerWidth };
    })()`)
    const capture = async (cdp, state) => {
      const { data } = await cdp.send('Page.captureScreenshot', { format: 'png' })
      writeFileSync(path.join(results, `startup-symbol-table-${state}.png`), Buffer.from(data, 'base64'))
    }
    await waitFor(() => setup.cdp.eval(`Boolean(document.querySelector('.symbol-table-shell .empty-state'))`),
      15000, 'empty symbol table')
    const empty = await shell(setup.cdp)
    check(empty.border > 0 && !empty.hasRows, `empty table: ${JSON.stringify(empty)}`)
    await stop(setup)

    // The host detects installed KiCad libraries even in an empty-data package.
    // Disable the auto-detected package in the closed fixture database.
    const db = new DatabaseSync(path.join(root, 'data', 'meta.db'))
    try { db.exec("UPDATE component_libraries SET enabled=0 WHERE id='default'") }
    finally { db.close() }

    writeFileSync(path.join(source, 'Startup.kicad_sym'),
      '(kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor) ' +
      '(symbol "StartupFixturePart" (property "Reference" "U") (property "Value" "StartupFixturePart")) ' +
      '(symbol "OtherFixture" (property "Reference" "R") (property "Value" "OtherFixture")))\n')
    const readLogs = () => readdirSync(path.join(root, 'data')).filter(name => /^forge.*\.log$/.test(name))
      .map(name => readFileSync(path.join(root, 'data', name), 'utf8')).join('\n')

    const imported = await launch({ autoImport: true })
    await waitFor(() => /Auto-import done: \+1 new symbols/.test(readLogs()), 20000, 'startup import committed the fixture library')
    await waitFor(() => imported.cdp.eval(`!document.querySelector('.modal-overlay') &&
      [...document.querySelectorAll('.symbol-card')].some(row => row.textContent.includes('StartupFixturePart'))`), 20000, 'imported component table')
    const light = await shell(imported.cdp)
    check(light.border > 0 && light.hasHeader && !light.overflow, `light table: ${JSON.stringify(light)}`)
    await capture(imported.cdp, 'imported')
    await imported.cdp.eval("document.querySelector('.toolbar-search').focus()")
    await imported.cdp.send('Input.insertText', { text: 'StartupFixturePart' })
    await waitFor(() => imported.cdp.eval(`document.querySelectorAll('[data-symbol-id]').length === 1 &&
      document.querySelector('[data-symbol-id]').textContent.includes('StartupFixturePart')`), 8000, 'filtered list')
    const id = await imported.cdp.eval("document.querySelector('[data-symbol-id]').dataset.symbolId")
    await imported.cdp.eval("document.querySelector('[data-symbol-id]').click()")
    await waitFor(() => imported.cdp.eval(`document.querySelector('.inspector-header-title h4')?.textContent === 'StartupFixturePart'
      && globalThis.__KF_APP_RUNTIME__.services.workspace.getSnapshot().selectedSymbolId === ${JSON.stringify(id)}
      && document.querySelector('[data-testid=sidebar-all-symbols-count]')?.textContent === '2'
      && document.querySelector('.selection-count')?.textContent.trim() === '已选择 1 / 当前结果 1'`), 8000, 'selected UUID, read-only details and counts')
    await stop(imported)

    const unchanged = await launch({ autoImport: true })
    // The dynamic port gives this launch its own localStorage origin.
    await unchanged.cdp.eval("localStorage.setItem('kf-dark', '1')")
    await unchanged.cdp.send('Page.reload')
    await unchanged.cdp.send('Emulation.setDeviceMetricsOverride', { width: 600, height: 800, deviceScaleFactor: 1, mobile: false })
    await waitFor(() => /Auto-import done: \+0 new symbols, \+0 new footprints, [1-9]\d* skipped/.test(readLogs()),
      20000, 'unchanged startup import skipped the existing source')
    await waitFor(() => unchanged.cdp.eval(`!document.querySelector('.modal-overlay') &&
      document.querySelector('.app')?.classList.contains('dark') && Boolean(document.querySelector('[data-symbol-id]'))`),
    20000, 'dark narrow component table')
    const dark = await shell(unchanged.cdp)
    check(dark.border > 0 && dark.hasHeader && dark.color !== light.color && !dark.overflow,
      `dark narrow table: ${JSON.stringify(dark)}`)
    await capture(unchanged.cdp, 'unchanged-dark')
    await stop(unchanged)
  })
}
