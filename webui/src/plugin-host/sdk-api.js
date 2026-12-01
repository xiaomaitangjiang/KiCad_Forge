// Every contribution belongs to the activation that registered it.
export function createRegistrationApis({ scope, identity, host, contracts, active }) {
  function register(api, setup) {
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

export function createDiagnosticsApi(host, identity) {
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
