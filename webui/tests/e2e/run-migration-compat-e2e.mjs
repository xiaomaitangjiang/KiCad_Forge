import { mkdirSync, readdirSync, renameSync, writeFileSync } from 'node:fs'
import path from 'node:path'
import { DatabaseSync } from 'node:sqlite'
import { check, copyRuntime, runAppFixture } from '../support/plugin-e2e-harness.mjs'

// The two packages are read-only inputs. Swap only installed runtime assets
// inside the disposable fixture. The library, database and profile stay put.
check(process.env.KFORGE_PREVIOUS_BUILD_ROOT, 'set KFORGE_PREVIOUS_BUILD_ROOT to an empty-data baseline package')
await runAppFixture('migration-compat', async ({root, launch, stop, json, waitFor}) => {
  const baseline = path.join(root, 'baseline-runtime')
  const migrated = path.join(root, 'migrated-runtime')
  mkdirSync(baseline)
  mkdirSync(migrated)
  copyRuntime(path.resolve(process.env.KFORGE_PREVIOUS_BUILD_ROOT), baseline)
  function relocate(from, to) {
    check([root, baseline, migrated].includes(from) && [root, baseline, migrated].includes(to), 'invalid fixture path')
    for (const name of readdirSync(from)) {
      if (['webui', 'plugins', 'config', 'licenses', 'KiCad_Forge.exe'].includes(name) || name.toLowerCase().endsWith('.dll')) {
        renameSync(path.join(from, name), path.join(to, name))
      }
    }
  }
  relocate(root, migrated)
  relocate(baseline, root)

  const library = path.join(root, 'fixture-symbols')
  mkdirSync(library)
  const setup = await launch()
  const post = (url, body) => json(url, {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)})
  const registration = await post(setup.origin + '/api/component-libraries', {action: 'add', name: 'Migration fixture', symbol_path: library})
  check(registration.ok, 'could not register fixture library')
  const workspaceId = registration.library.id
  await post(setup.origin + '/api/config', {active_component_library: workspaceId})
  await stop(setup)
  const db = new DatabaseSync(path.join(root, 'data', 'meta.db'))
  try { db.exec("UPDATE component_libraries SET enabled=0 WHERE id='default'") }
  finally { db.close() }
  writeFileSync(path.join(library, 'Migration.kicad_sym'),
    '(kicad_symbol_lib (version 20231120) (generator kicad_symbol_editor) (symbol "MigrationFixture" (property "Reference" "U") (property "Value" "MigrationFixture")))\n')

  async function verify(autoImport) {
    const session = await launch({autoImport})
    try {
      const config = await json(session.origin + '/api/config')
      check(config.active_component_library === workspaceId, 'saved workspace changed')
      return await waitFor(() => session.cdp.eval(`[...document.querySelectorAll('[data-symbol-id]')]
        .find(row => row.textContent.includes('MigrationFixture'))?.dataset.symbolId`), 20000, 'persisted fixture UUID')
    } finally { await stop(session) }
  }

  const uuid = await verify(true)
  relocate(root, baseline)
  relocate(migrated, root)
  check(await verify(false) === uuid, 'upgrade changed the fixture UUID')
  relocate(root, migrated)
  relocate(baseline, root)
  check(await verify(false) === uuid, 'rollback changed the fixture UUID')
})
