import type { PluginContext, DiagnosticsApi } from '@kiforge/plugin-sdk'
import type { SlotHost } from './slot-host.ts'
import type { Identity } from './plugin-types.ts'
import type { PluginScope } from './plugin-scope.ts'
import type { createContractRegistry } from './contracts.ts'

// Every contribution belongs to the activation that registered it.
export function createRegistrationApis({ scope, identity, host, contracts, active }: {scope: PluginScope; host: SlotHost; identity: Identity; contracts: ReturnType<typeof createContractRegistry>; active(api: string): boolean}): Pick<PluginContext, 'slots' | 'views' | 'contracts'> {
  function register(api: string, setup: () => () => void) {
    return active(api) ? scope.add(setup()) : () => {}
  }

  return {
    slots: {
      register: (slot, entry) => register('slots.register', () => host.register(slot, entry, identity)),
      onDeclared: (slot, listener) => register('slots.onDeclared', () => host.onDeclared(slot, listener)),
    },
    views: {
      register: view => register('views.register', () => host.registerRootView(view, identity)),
    },
    contracts: {
      provide: (name, version, value) => register('contracts.provide', () =>
        contracts.provide(identity, name, version, value)),
      require: (name, range = '*') => contracts.require(identity, name, range),
      get: name => contracts.get(name),
    },
  }
}

export function createDiagnosticsApi(host: SlotHost, identity: Identity): DiagnosticsApi {
  return {
    report(report) {
      host.diagnostics.push({
        code: report?.code || 'plugin/report',
        severity: report?.severity || 'info',
        message: report?.message || '',
        detail: report?.detail,
        plugin: identity.id,
      })
    },
  }
}
