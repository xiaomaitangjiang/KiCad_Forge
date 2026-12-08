import type {PluginContext, ModelApi} from '@kiforge/plugin-sdk'
import type {PluginScope} from './plugin-scope.ts'
import type {SlotHost} from './slot-host.ts'
import type {createContractRegistry} from './contracts.ts'
import type {createConfigApi} from './config.ts'
import type {createHostServices} from './host-services.ts'
type Identity = PluginContext['plugin']
interface Options {
  scope: PluginScope; identity: Identity; host: SlotHost; services?: Partial<ReturnType<typeof createHostServices>>
  contracts: ReturnType<typeof createContractRegistry>; configApi: ReturnType<typeof createConfigApi>
  fetchImpl: typeof fetch; resolveImportProvider(id: string): {pluginId: string; analyzeAction: string; importAction: string}
  warnedPlugins?: Set<string>; consoleImpl?: Pick<Console, 'info' | 'warn' | 'error'>
}
import { useSyncExternalStore } from 'react'
import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { createDiagnosticsApi, createRegistrationApis } from './sdk-api.ts'
import { createImportsApi, createTasksApi } from './tasks-api.ts'

export function warnDeprecated(host: SlotHost, identity: Identity, warnedPlugins: Set<string>) {
  if (warnedPlugins.has(identity.id)) return
  warnedPlugins.add(identity.id)
  host.diagnostics.push({
    code: 'sdk/deprecated-api', severity: 'warning', plugin: identity.id,
    message: 'Use frontend.requires and ctx.contracts.provide in place of inject and ctx.provide.',
  })
}

export function createPluginContext({
  scope, identity, host, services = {}, contracts, configApi, fetchImpl, resolveImportProvider,
  warnedPlugins = new Set(), consoleImpl = console,
}: Options) {
  const diagnostics = createDiagnosticsApi(host, identity)
  function active(api: string) {
    if (scope.active) return true
    diagnostics.report({ code: 'plugin/inactive-context', severity: 'warning',
      message: `Cannot use ${api} after plugin deactivation` })
    return false
  }

  const apis = createRegistrationApis({ scope, identity, host, contracts, active })
  const tasks = createTasksApi(identity.id, fetchImpl)
  scope.add(tasks.dispose)
  const imports = createImportsApi(tasks, fetchImpl, { resolveProvider: resolveImportProvider })
  scope.add(imports.dispose)
  const context = {
    plugin: identity, ...apis, config: configApi, diagnostics, tasks, imports,
    logger: {
      info: (...args: unknown[]) => consoleImpl.info(`[plugin:${identity.id}]`, ...args),
      warn: (...args: unknown[]) => consoleImpl.warn(`[plugin:${identity.id}]`, ...args),
      error: (...args: unknown[]) => consoleImpl.error(`[plugin:${identity.id}]`, ...args),
    },
    model: {
      createStore<T>(initial: T) {
        const store = createSnapshotStore(initial)
        scope.add(store.dispose)
        return store
      },
      useSnapshot: store => useSyncExternalStore(store.subscribe, store.getSnapshot, store.getSnapshot),
    } satisfies ModelApi,
    effect(setup: Parameters<PluginContext['effect']>[0]) {
      return active('effect') ? scope.effect(setup) : () => {}
    },
    on(event: string, listener: () => void | Promise<void>) {
      if (event !== 'dispose') {
        const message = `Unsupported plugin event: ${event}`
        diagnostics.report({ code: 'sdk/unsupported-event', severity: 'warning', message })
        throw new TypeError(message)
      }
      return active('on') ? scope.onDispose(listener) : () => {}
    },
    provide(name: string, value: unknown) {
      if (!active('provide')) return () => {}
      warnDeprecated(host, identity, warnedPlugins)
      if (contracts.resolve(name)?.pluginId !== identity.id) {
        return apis.contracts.provide(name, '0.0.0', value)
      }
    },
  }
  for (const [name, value] of Object.entries(services)) {
    Object.defineProperty(context, name, { value, configurable: true, enumerable: true })
  }
  return context as typeof context & typeof services
}
