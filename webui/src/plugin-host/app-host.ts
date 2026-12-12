import type {PluginContext, WorkspaceSnapshot} from '@kiforge/plugin-sdk'
import type {Refresh} from './host-services.ts'
// Main-window plugin runtime. The prototype page builds its own runtime; the
// real app shares this singleton so slots/views live outside React state.
import { createSlotHost } from './slot-host.ts'
import { createPluginLoader } from './loader.ts'
import { createHostServices } from './host-services.ts'
import { createPluginStateApi } from './plugin-state-api.ts'

const scope: WorkspaceSnapshot = { workspaceId: null, selectedSymbolId: null, libraryFilterId: null }
let refresh: Refresh = {}
const overlays: NonNullable<PluginContext['overlays']> = {}

const services = createHostServices({
  getRefresh: () => refresh,
  overlays,
})

const host = createSlotHost({
  viewSlot: 'app.view',
  auxSlot: 'app.aux',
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

const loader = createPluginLoader({
  host,
  services,
  stateApi: createPluginStateApi(),
})

let started: ReturnType<typeof loader.loadAll> | null = null

export const appPluginRuntime = {
  host,
  loader,
  services,
  setPluginModal(Modal: NonNullable<PluginContext['overlays']>['Modal']) {
    overlays.Modal = Modal
  },
  setScope(next: Partial<WorkspaceSnapshot>) {
    Object.assign(scope, next)
    services.workspace.setScope(scope)
  },
  setRefresh(next: Refresh) {
    refresh = { ...refresh, ...next }
  },
  start(manifests?: Promise<unknown>) {
    if (!started) started = loader.loadAll({ manifests })
    return started
  },
  async dispose() {
    started = null
    await loader.dispose()
  },
}

// Read-only diagnostic handle for the acceptance harness; the app itself never
// depends on it.
globalThis.__KF_APP_RUNTIME__ = appPluginRuntime
