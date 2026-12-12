import type { PluginDefinition } from '@kiforge/plugin-sdk'
import type { SlotHost } from './slot-host.ts'
import type { Descriptor, Requirement } from './plugin-types.ts'
import type { createHostServices } from './host-services.ts'
import type { createPluginStateApi } from './plugin-state-api.ts'
import { asApiError } from '../api.ts'

type Services = Partial<ReturnType<typeof createHostServices>>
interface PluginRecord {
  id: string; name: string; version: string; descriptor: Descriptor; enabled: boolean
  revision: number; status: string; error: string | null; scope: ReturnType<typeof createPluginScope> | null
  activationEpoch?: number; activating?: boolean; requestedEnabled?: boolean; stateEpoch?: number
  statePending?: Promise<unknown>; disposing?: Promise<unknown> | null; styleNodes?: HTMLLinkElement[]
  legacyRequires?: Requirement[]; configApi?: ReturnType<typeof createConfigApi>
}
type Apply = (context: ReturnType<typeof createPluginContext>) => ReturnType<PluginDefinition['apply']>
type Entry = (Pick<PluginDefinition, 'name' | 'inject'> & {apply: Apply}) | (Apply & Pick<PluginDefinition, 'inject'>)
interface PluginModule {
  default?: Entry; plugin?: Entry; __reactUseState?: unknown; __reactVersion?: string
}
// Frontend plugin activations are scoped to one generation and scheduled by contract availability.
import { SDK_VERSION } from '@kiforge/plugin-sdk'
import { createPluginScope } from './plugin-scope.ts'
import { createPluginContext, warnDeprecated } from './plugin-context.ts'
import { createContractRegistry } from './contracts.ts'
import { createConfigApi } from './config.ts'
import {
  checkManifestCompatibility,
  inspectContractRequirements,
  orderPluginsByContracts,
} from './manifest-check.ts'
function moduleDefault(module: PluginModule) {
  return module?.default ?? module?.plugin
}
export function createPluginLoader({ host, services = {}, stateApi = null, fetchImpl = globalThis.fetch }: {host: SlotHost; services?: Services; stateApi?: ReturnType<typeof createPluginStateApi> | null; fetchImpl?: typeof fetch}) {
  const warnedPlugins = new Set<string>()
  let reconcileScheduled = false
  let reconciling = false
  let reconcileAgain = false
  let disposed = false
  const contracts = createContractRegistry({
    report: (item) => {
      host.diagnostics.push(item)
    },
    onChange: () => scheduleReconcile(),
  })

  // Host-owned contracts are available to manifest consumers independently of
  // any plugin provider. Per-plugin tasks/imports are injected directly.
  for (const name of ['symbols', 'libraries', 'footprints', 'commands', 'workspace', 'graphics'] as const) {
    if (services[name]) {
      contracts.provide({ id: 'host' }, `kiforge.${name}`, '1.0.0', services[name])
    }
  }
  const plugins: PluginRecord[] = []
  const availableProviders = new Map<string, PluginRecord>()
  const discoveredSettingsOwners = new Set<string>()
  const discoveredSettingsEntries = new Map<string, Parameters<SlotHost['renderEntry']>[0]>()
  host.subscribe('settings.section', () => {
    for (const entry of host.entries('settings.section')) {
      const owner = host.contributionFor(entry)?.pluginId
      if (owner) {
        discoveredSettingsOwners.add(owner)
        discoveredSettingsEntries.set(owner, entry)
      }
    }
  })
  const runtimeChecks: {reactSame: boolean | null; reactVersion: string | null; pluginReactVersion: string | null | undefined} = {
    reactSame: null,
    reactVersion: null,
    pluginReactVersion: null,
  }
  const listeners = new Set<() => void>()
  let cachedSnapshot: ReturnType<typeof project> = []

  function project() {
    return plugins.map((plugin) => ({
      id: plugin.id,
      name: plugin.name,
      version: plugin.version,
      enabled: plugin.enabled,
      status: plugin.status,
      error: plugin.error,
    }))
  }

  function notify() {
    cachedSnapshot = project()
    for (const listener of listeners) listener()
  }
  function find(id: string) {
    return availableProviders.get(id)
  }

  function scheduleReconcile() {
    if (disposed || reconcileScheduled) return
    reconcileScheduled = true
    queueMicrotask(() => {
      reconcileScheduled = false
      void reconcileContracts()
    })
  }
  async function disposeRecord(record: PluginRecord) {
    const epoch = invalidateActivation(record)
    const scope = record.scope
    record.scope = null
    const disposal = scope?.dispose() ?? record.disposing
    removeStyles(record)
    if (disposal) {
      record.disposing = disposal
      await disposal
      if (record.disposing === disposal) record.disposing = null
    }
    return epoch
  }

  async function reconcileContracts() {
    if (disposed) return
    if (reconciling) {
      reconcileAgain = true
      return
    }
    reconciling = true
    const activations = []
    try {
      let changed = true
      while (changed && !disposed) {
        changed = false
        for (const record of plugins) {
          if (disposed || !record.enabled || record.requestedEnabled === false) continue
          // loadAll owns the initial manifest order. Activations already in flight
          // check their dependencies again after import and config loading.
          if (record.status === 'idle' || (record.activating && !record.scope)) continue
          const inspection = inspect(record)
          if ((inspection.incompatible.length || inspection.missing.length) && record.scope) {
            const epoch = await disposeRecord(record)
            changed = true
            if (disposed || !record.enabled || find(record.id)?.requestedEnabled === false || record.activationEpoch !== epoch) continue
          }
          if (inspection.incompatible.length) {
            record.status = 'error'
            record.error = inspection.incompatible
              .map((item) => `${item.contract}@${item.range} needs ${item.provider.version}`)
              .join('; ')
            notify()
            continue
          }
          const item = inspection.missing.find((entry) => entry.perPluginOnly)
          if (item) {
            record.status = 'error'
            record.error = `${item.contract} is per-plugin and cannot be declared in frontend.requires`
            host.diagnostics.push({
              code: 'contract/per-plugin-only',
              severity: 'error',
              message: `${record.id}: ${record.error}`,
              detail: { plugin: record.id, contract: item.contract },
            })
            notify()
            continue
          }
          if (inspection.missing.length) {
            if (record.status !== 'waiting') {
              record.status = 'waiting'
              record.error = null
              notify()
            }
            continue
          }
          if (!record.scope && record.status === 'waiting') {
            activations.push(activate(record))
          }
        }
      }
    } finally {
      reconciling = false
      if (reconcileAgain) {
        reconcileAgain = false
        scheduleReconcile()
      }
    }
    // A provider can disappear while a resumed consumer is still inside apply.
    // Release the reconciliation lock before waiting for plugin-owned promises.
    await Promise.all(activations)
  }
  function configRemote(pluginId: string) {
    const url = `/api/plugin-config/${encodeURIComponent(pluginId)}`
    return {
      async get() {
        const response = await fetchImpl(url, { cache: 'no-store' })
        if (!response.ok) return null
        const body = await response.json()
        return body?.config ?? body ?? null
      },
      async set(_pluginId: string, value: Record<string, unknown>) {
        const response = await fetchImpl(url, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body: JSON.stringify(value),
        })
        if (!response.ok) {
          let detail = ''
          try {
            detail = (await response.json())?.error ?? ''
          } catch {
            // ignore non-JSON bodies
          }
          throw new Error(detail || `config write failed: HTTP ${response.status}`)
        }
      },
    }
  }
  async function importPlugin(descriptor: Descriptor): Promise<PluginModule> {
    const frontend = descriptor.frontend
    if (!frontend?.entry_url) throw new Error('plugin has no frontend entry')
    const url = new URL(frontend.entry_url, globalThis.location.origin)
    url.searchParams.set('v', frontend.version || descriptor.version || '0')
    return import(/* @vite-ignore */ url.href)
  }
  function resolveImportProvider(id: string) {
    const record = find(id)
    if (!record) throw new Error(`Unknown import provider: ${id}`)
    const descriptor = record.descriptor
    if (record.enabled === false) {
      throw new Error(`Import provider is disabled: ${id}`)
    }
    const actions = descriptor.actions ?? []
    const staged = actions.filter((action) => action.protocol === 'staged-import-v1')
    if (staged.length !== 1) {
      throw new Error(`Import provider ${id} must declare exactly one staged-import-v1 action`)
    }
    const action = staged[0]
    if (!action.analyze_action || !actions.some((candidate) => candidate.id === action.analyze_action)) {
      throw new Error(`Import provider ${id} must declare its analyze_action`)
    }
    return { pluginId: id, importAction: action.id, analyzeAction: action.analyze_action }
  }

  function inspect(record: PluginRecord) {
    return inspectContractRequirements({
      descriptor: record.descriptor, contracts, extraRequires: record.legacyRequires,
    })
  }

  function requirementsReady(record: PluginRecord) {
    const inspection = inspect(record)
    if (inspection.incompatible.length) {
      const item = inspection.incompatible[0]
      const message = `${record.id} requires ${item.contract}@${item.range}, but ${item.provider.pluginId} provides ${item.provider.version}`
      host.diagnostics.push({
        code: 'contract/version-incompatible',
        severity: 'error',
        message,
        detail: {
          plugin: record.id,
          contract: item.contract,
          range: item.range,
          provider: item.provider.pluginId,
          version: item.provider.version,
        },
      })
      throw new Error(message)
    }
    const perPluginOnly = inspection.missing.find((item) => item.perPluginOnly)
    if (perPluginOnly) {
      const message = `${perPluginOnly.contract} is per-plugin and cannot be declared in frontend.requires`
      host.diagnostics.push({
        code: 'contract/per-plugin-only',
        severity: 'error',
        message: `${record.id}: ${message}`,
        detail: { plugin: record.id, contract: perPluginOnly.contract },
      })
      throw new Error(message)
    }
    if (inspection.missing.length) {
      record.status = 'waiting'
      record.error = null
      notify()
      return false
    }

    return true
  }
  async function activate(record: PluginRecord) {
    if (disposed || !record.enabled || record.requestedEnabled === false || record.scope || record.activating) return
    const epoch = (record.activationEpoch ?? 0) + 1
    record.activationEpoch = epoch
    record.activating = true
    const isCurrent = () => !disposed && record.enabled && record.requestedEnabled !== false && record.activationEpoch === epoch
    record.status = 'loading'
    record.error = null
    notify()
    try {
      if (record.disposing) {
        await record.disposing.catch(() => {})
        if (!isCurrent()) return
      }
      const module = await importPlugin(record.descriptor)
      if (!isCurrent()) return
      const exported = moduleDefault(module)
      const definition = typeof exported === 'function'
        ? { name: record.id, inject: exported.inject, apply: exported }
        : exported
      if (typeof definition?.apply !== 'function') {
        throw new Error('plugin bundle default export is not a KiForge plugin')
      }
      const identity = { id: record.id, version: record.version }
      const compatibility = checkManifestCompatibility({
        descriptor: record.descriptor,
        sdkVersion: SDK_VERSION,
        identity,
      })
      if (!compatibility.ok) {
        host.diagnostics.push({
          code: compatibility.code,
          severity: 'error',
          message: compatibility.message,
          detail: compatibility.detail,
        })
        throw new Error(compatibility.message)
      }
      record.legacyRequires = (definition.inject ?? []).map(contract => ({ contract, range: '*' }))
      if (record.legacyRequires.length) warnDeprecated(host, identity, warnedPlugins)
      if (!requirementsReady(record)) return
      const configApi = getConfigApi(record.id)!
      await configApi.load().catch(() => undefined)
      if (!isCurrent() || !requirementsReady(record)) return
      const scope = createPluginScope({
        onError: error => host.diagnostics.push({
          code: 'plugin/dispose-error', severity: 'warning', plugin: record.id,
          message: asApiError(error).message,
        }),
      })
      record.scope = scope
      insertStyles(record)
      const context = createPluginContext({
        scope, identity, host, services, contracts, configApi, fetchImpl, resolveImportProvider, warnedPlugins,
      })
      if (module.__reactUseState) {
        runtimeChecks.pluginReactVersion = module.__reactVersion
        runtimeChecks.reactSame = module.__reactUseState === globalThis.__KF_RUNTIME__?.React.useState
      }
      record.status = 'active'
      notify()
      if (!scope.active) return
      const result = definition.apply(context)
      scope.add(typeof result === 'function' ? result : await result)
    } catch (error) {
      if (disposed || record.activationEpoch !== epoch) return
      const cleanupEpoch = await disposeRecord(record)
      if (disposed || record.activationEpoch !== cleanupEpoch) return
      record.status = 'error'
      record.error = asApiError(error).message
      notify()
    } finally {
      if (record.activationEpoch === epoch) record.activating = false
    }
  }
  function invalidateActivation(record: PluginRecord) {
    record.activationEpoch = (record.activationEpoch ?? 0) + 1
    record.activating = false
    return record.activationEpoch
  }

  async function loadHostDiagnostics() {
    try {
      const response = await fetchImpl('/api/plugin-diagnostics', { cache: 'no-store' })
      if (!response.ok) return
      const items = await response.json()
      for (const item of Array.isArray(items) ? items : []) {
        host.diagnostics.push({
          code: item.code || 'manifest/error',
          severity: item.severity || 'error',
          message: item.message || '',
          detail: item.detail ?? { pluginId: item.plugin_id },
        })
      }
    } catch {
      // Diagnostics are best-effort; a missing route must not block loading.
    }
  }
  async function fetchManifests() {
    const response = await fetchImpl('/api/plugins', { cache: 'no-store' })
    if (!response.ok) throw new Error('GET /api/plugins failed: HTTP ' + response.status)
    return response.json()
  }
  async function loadAll({ filter, manifests: initial }: {manifests?: Promise<unknown>; filter?(descriptor: Descriptor): boolean} = {}) {
    if (disposed) return cachedSnapshot
    await loadHostDiagnostics()
    if (disposed) return cachedSnapshot
    const manifests = initial ? await initial : await fetchManifests()
    if (initial && !Array.isArray(manifests)) throw new Error('Plugin discovery failed')
    if (disposed) return cachedSnapshot
    availableProviders.clear()
    plugins.length = 0
    for (const manifest of Array.isArray(manifests) ? manifests : []) {
      if (!manifest?.id) continue
      // The manifest is the single source of truth for a plugin icon. The slot
      // host resolves it for contributions that do not pass a React icon, so
      // built-in and third-party plugins use the same mechanism.
      host.setPluginIcon?.(manifest.id, manifest.icon_url ?? null)
      const record: PluginRecord = {
        id: manifest.id,
        name: manifest.name,
        version: manifest.version,
        descriptor: manifest,
        enabled: manifest.enabled !== false,
        revision: Number.isInteger(manifest.revision) ? manifest.revision : 0,
        status: 'idle',
        error: null,
        scope: null,
      }
      // Python-only providers participate in the same persisted state queue;
      // only frontend records participate in activation/snapshots.
      availableProviders.set(manifest.id, record)
      if (!manifest.frontend?.entry_url || (filter && !filter(manifest))) continue
      plugins.push(record)
    }
    notify()
    // Sequential so a page plugin declares its child slots before an extender
    // registers into them, and contract providers run before their consumers.
    const ordered = orderPluginsByContracts(plugins, (item) => host.diagnostics.push(item))
    for (const record of ordered) {
      if (disposed) break
      if (!record.enabled) {
        record.status = 'disabled'
        notify()
        continue
      }
      await activate(record)
    }
    await reconcileContracts()
    return cachedSnapshot
  }
  async function setEnabled(id: string, enabled: boolean) {
    const record = find(id)
    if (disposed || !record) return
    const request = (record.stateEpoch ?? 0) + 1
    record.stateEpoch = request
    record.requestedEnabled = enabled
    if (!enabled && !record.scope) invalidateActivation(record)
    const isCurrent = () => !disposed && record.stateEpoch === request
    let remote = null
    if (stateApi) {
      try {
        // Persist in invocation order: a later toggle must use the preceding
        // reply's revision even when that reply no longer owns the UI state.
        const write = (record.statePending ?? Promise.resolve()).then(async () => {
          const reply = await stateApi.set(id, enabled, record.revision)
          if (Number.isInteger(reply?.revision)) record.revision = reply.revision
          return reply
        })
        record.statePending = write.catch(() => {})
        remote = await write
        if (!isCurrent()) return remote
        if (typeof remote?.enabled === 'boolean' && remote.enabled !== enabled) {
          enabled = remote.enabled
        }
      } catch (error) {
        if (!isCurrent()) return null
        host.diagnostics.push({
          code: 'plugin/state-failed',
          severity: 'error',
          message: `Cannot ${enabled ? 'enable' : 'disable'} ${id}: ${asApiError(error).message}`,
          detail: { plugin: id, enabled },
        })
        // 404 means the prototype/mock host has no state API; keep local toggle.
        if (asApiError(error).status !== 404) {
          record.requestedEnabled = record.enabled
          // A rejected disable may have invalidated an activation in flight;
          // resume it using a fresh generation without replacing a live scope.
          if (record.descriptor.frontend?.entry_url && record.enabled && !record.scope) await activate(record)
          throw error
        }
      }
    }
    if (!isCurrent()) return remote
    record.enabled = enabled
    record.requestedEnabled = enabled
    if (!record.descriptor.frontend?.entry_url) {
      record.status = enabled ? 'idle' : 'disabled'
      notify()
      return remote
    }
    if (enabled) {
      await activate(record)
    } else if (record.scope) {
      await disposeRecord(record)
      if (!isCurrent()) return remote
      record.status = 'disabled'
      notify()
    } else {
      record.status = 'disabled'
      notify()
    }
    return remote
  }

  function getDescriptor(id: string) {
    return find(id)?.descriptor
  }
  function getConfigApi(id: string) {
    const record = find(id)
    if (!record) return undefined
    const schema = record.descriptor.config?.schema ?? record.descriptor.config ?? {}
    if (!record.configApi) {
      record.configApi = createConfigApi({ pluginId: id, schema, remote: configRemote(id) })
    }
    return record.configApi
  }
  function hasSettingsSection(id: string) {
    return discoveredSettingsOwners.has(id)
      || host.entries('settings.section').some(entry => host.contributionFor(entry)?.pluginId === id)
  }
  function getSettingsEntry(id: string) {
    return discoveredSettingsEntries.get(id)
      ?? host.entries('settings.section').find(entry => host.contributionFor(entry)?.pluginId === id)
  }

  async function dispose() {
    disposed = true
    await Promise.all([...plugins].reverse().map(disposeRecord))
    plugins.length = 0
    notify()
  }
  function insertStyles(record: PluginRecord) {
    removeStyles(record)
    record.styleNodes = []
    for (const href of record.descriptor.frontend?.styles ?? []) {
      const link = document.createElement('link')
      link.rel = 'stylesheet'
      link.href = href
      link.dataset.kforgePlugin = record.id
      document.head.append(link)
      record.styleNodes.push(link)
    }
  }
  function removeStyles(record: PluginRecord) {
    for (const node of record.styleNodes ?? []) node.remove()
    record.styleNodes = []
  }

  return {
    loadAll,
    setEnabled,
    getDescriptor,
    getConfigApi,
    hasSettingsSection,
    getSettingsEntry,
    dispose,
    subscribe(listener: () => void) {
      listeners.add(listener)
      return () => listeners.delete(listener)
    },
    getSnapshot: () => cachedSnapshot,
    runtimeChecks,
    contracts,
  }
}
