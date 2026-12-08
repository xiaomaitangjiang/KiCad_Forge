import type { api } from '../../webui/src/api.ts'

declare const host: typeof api
declare const config: Parameters<typeof host.saveTypeMatching>[0]['config']
const target = { target_library_id: 'parts', operation_id: 'op', dry_run: true, renames: {} }

host.saveConfig({ 'workbench.layout.v1': '{}', write_kf_id_to_file: false })
host.saveConfig({ active_component_library: '' })
host.saveComponentType({ action: 'update', id: 'relay', icon: '' })
host.saveCompLibrary({ action: 'update', id: 'workspace', locked: true })
host.pasteSymbols({ ...target, items: [{ name: 'LM358' }] })
host.moveSymbols({ ...target, token: 'cut' })
host.previewTypeMatching({ config, sample: { name: 'LM358' } })
host.applyTypeMatching({ expected_revision: 3, library_id: 'parts' })
// @ts-expect-error the config field is a boolean even for partial writes
host.saveConfig({ write_kf_id_to_file: 'false' })
// @ts-expect-error updating a type requires its identity
host.saveComponentType({ action: 'update', color: '' })
// @ts-expect-error a library lock update requires a workspace
host.saveCompLibrary({ action: 'update', locked: true })
// @ts-expect-error a move requires the cut token
host.moveSymbols({ ...target, items: [] })
// @ts-expect-error pasting requires the exported items
host.pasteSymbols({ ...target, token: 'cut' })
// @ts-expect-error sample preview and database scope are exclusive
host.previewTypeMatching({ config, sample: {}, library_id: 'parts' })
// @ts-expect-error applying saved rules requires the revision
host.applyTypeMatching({ config })
