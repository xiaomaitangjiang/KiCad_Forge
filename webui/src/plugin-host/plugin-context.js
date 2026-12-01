import { useSyncExternalStore } from 'react'
import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { createDiagnosticsApi, createRegistrationApis } from './sdk-api.js'
import { createImportsApi, createTasksApi } from './tasks-api.js'

export function warnDeprecated(host, identity, warnedPlugins) {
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
}) {
  const diagnostics = createDiagnosticsApi(host, identity)
  function active(api) {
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
    logger: Object.fromEntries(['info', 'warn', 'error'].map(level => [
      level, (...args) => consoleImpl[level](`[plugin:${identity.id}]`, ...args),
    ])),
    model: {
      createStore(initial) {
        const store = createSnapshotStore(initial)
        scope.add(store.dispose)
        return store
      },
      useSnapshot: store => useSyncExternalStore(store.subscribe, store.getSnapshot, store.getSnapshot),
    },
    effect(setup) {
      return active('effect') ? scope.effect(setup) : () => {}
    },
    on(event, listener) {
      if (event !== 'dispose') {
        const message = `Unsupported plugin event: ${event}`
        diagnostics.report({ code: 'sdk/unsupported-event', severity: 'warning', message })
        throw new TypeError(message)
      }
      return active('on') ? scope.onDispose(listener) : () => {}
    },
    provide(name, value) {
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
  return context
}
