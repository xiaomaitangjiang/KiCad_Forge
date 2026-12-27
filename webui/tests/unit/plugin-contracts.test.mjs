import { test } from 'node:test'
import assert from 'node:assert/strict'
import {
  compareVersions as compareContractVersions,
  createContractRegistry,
  satisfiesRange,
  ContractError,
} from '../../src/plugin-host/contracts.ts'
import {
  checkManifestCompatibility,
  inspectContractRequirements,
  orderPluginsByContracts,
} from '../../src/plugin-host/manifest-check.ts'
import { compareVersions, normalizeVersion } from '../../src/lib/version.ts'

// ---------- Contract Registry ----------

function registryWithLog() {
  const reports = []
  const registry = createContractRegistry({ report: (item) => reports.push(item) })
  return { registry, reports }
}

test('version ranges cover caret, tilde and comparators', () => {
  assert.equal(compareContractVersions('1.0.0', '1.0.0-rc.1'), 1)
  assert.equal(satisfiesRange('1.2.3', '^1.0.0'), true)
  assert.equal(satisfiesRange('2.0.0', '^1.0.0'), false)
  assert.equal(satisfiesRange('1.2.9', '~1.2.0'), true)
  assert.equal(satisfiesRange('1.3.0', '~1.2.0'), false)
  assert.equal(satisfiesRange('1.0.0-rc.2', '>=1.0.0-rc.1 <2.0.0'), true)
  assert.equal(satisfiesRange('1.0.0', '>=1.0.0-rc.1 <2.0.0'), true)
})

test('provider lifetime and compatible consumer', () => {
  const { registry } = registryWithLog()
  const impl = { query: () => 42 }
  const dispose = registry.provide({ id: 'a' }, 'demo.supplier', '1.0.0', impl)
  assert.equal(registry.require({ id: 'b' }, 'demo.supplier', '^1.0.0'), impl)
  dispose()
  assert.equal(registry.get('demo.supplier'), undefined)
})

test('duplicate provider is diagnostics-scoped and keeps the first provider', () => {
  const { registry, reports } = registryWithLog()
  const first = { id: 'first' }
  const second = { id: 'second' }
  registry.provide(first, 'demo.supplier', '1.0.0', { owner: 'first' })
  assert.throws(
    () => registry.provide(second, 'demo.supplier', '1.0.0', { owner: 'second' }),
    (error) => error instanceof ContractError && error.code === 'contract/duplicate-provider',
  )
  assert.deepEqual(registry.require({ id: 'consumer' }, 'demo.supplier', '^1.0.0'), { owner: 'first' })
  assert.equal(reports.length, 1)
  assert.equal(reports[0].code, 'contract/duplicate-provider')
  assert.equal(reports[0].detail.existing, 'first')
  assert.equal(reports[0].detail.attempted, 'second')
})

test('same plugin may replace its own provider on restart', () => {
  const { registry } = registryWithLog()
  const identity = { id: 'a' }
  registry.provide(identity, 'demo.supplier', '1.0.0', { generation: 1 })
  registry.provide(identity, 'demo.supplier', '1.0.0', { generation: 2 })
  assert.deepEqual(registry.require({ id: 'b' }, 'demo.supplier', '^1.0.0'), { generation: 2 })
})

test('incompatible consumer fails without affecting provider or other consumers', () => {
  const { registry, reports } = registryWithLog()
  registry.provide({ id: 'provider' }, 'demo.supplier', '1.0.0', { owner: 'provider' })
  assert.throws(
    () => registry.require({ id: 'consumer' }, 'demo.supplier', '^2.0.0'),
    (error) => error instanceof ContractError && error.code === 'contract/version-incompatible',
  )
  assert.deepEqual(registry.require({ id: 'other' }, 'demo.supplier', '^1.0.0'), { owner: 'provider' })
  assert.equal(reports[0].code, 'contract/version-incompatible')
  assert.equal(reports[0].detail.version, '1.0.0')
})

test('missing provider is reported and throws', () => {
  const { registry, reports } = registryWithLog()
  assert.throws(
    () => registry.require({ id: 'consumer' }, 'missing.contract'),
    (error) => error instanceof ContractError && error.code === 'contract/missing-provider',
  )
  assert.equal(reports[0].code, 'contract/missing-provider')
})

// ---------- Manifest Compatibility & Ordering ----------

const SDK = '1.0.0'

function manifestSetup() {
  const reports = []
  const contracts = createContractRegistry({ report: (item) => reports.push(item) })
  contracts.provide({ id: 'provider' }, 'demo.supplier', '1.0.0', { ok: true })
  return { contracts, reports }
}

test('compatible manifest passes SDK and contract checks', () => {
  const { contracts } = manifestSetup()
  const descriptor = {
    engines: { sdk: '^1.0.0' },
    frontend: { requires: [{ contract: 'demo.supplier', range: '^1.0.0' }] },
  }
  const result = checkManifestCompatibility({
    descriptor,
    sdkVersion: SDK,
    identity: { id: 'consumer' },
  })
  assert.equal(result.ok, true)
  assert.deepEqual(
    inspectContractRequirements({ descriptor, contracts, identity: { id: 'consumer' } }),
    { missing: [], incompatible: [] },
  )
})

test('incompatible SDK is rejected for this plugin only', () => {
  const { contracts } = manifestSetup()
  const result = checkManifestCompatibility({
    descriptor: { engines: { sdk: '^2.0.0' } },
    sdkVersion: SDK,
    identity: { id: 'future-plugin' },
  })
  assert.equal(result.ok, false)
  assert.equal(result.code, 'manifest/unsupported-sdk')
  assert.deepEqual(contracts.require({ id: 'unrelated' }, 'demo.supplier', '^1.0.0'), { ok: true })
})

test('incompatible contract version is reported without affecting others', () => {
  const { contracts } = manifestSetup()
  const inspection = inspectContractRequirements({
    descriptor: { frontend: { requires: [{ contract: 'demo.supplier', range: '^2.0.0' }] } },
    contracts,
    identity: { id: 'consumer' },
  })
  assert.equal(inspection.missing.length, 0)
  assert.equal(inspection.incompatible.length, 1)
  assert.equal(inspection.incompatible[0].provider.version, '1.0.0')
  assert.deepEqual(contracts.require({ id: 'other' }, 'demo.supplier', '^1.0.0'), { ok: true })
})

test('missing required contract waits instead of failing', () => {
  const { contracts } = manifestSetup()
  const inspection = inspectContractRequirements({
    descriptor: { frontend: { requires: [{ contract: 'missing.contract', range: '*' }] } },
    contracts,
    identity: { id: 'consumer' },
  })
  assert.equal(inspection.missing.length, 1)
  assert.equal(inspection.incompatible.length, 0)
})

test('per-plugin tasks/imports cannot be declared as manifest contracts', () => {
  const { contracts } = manifestSetup()
  const inspection = inspectContractRequirements({
    descriptor: {
      frontend: { requires: [{ contract: 'kiforge.tasks', range: '^1.0.0' }] },
    },
    contracts,
    identity: { id: 'consumer' },
  })
  assert.equal(inspection.missing.length, 1)
  assert.equal(inspection.missing[0].perPluginOnly, true)
})

test('contract providers activate before consumers regardless of API order', () => {
  const reports = []
  const records = [
    { id: 'page', descriptor: { frontend: { requires: [{ contract: 'demo.supplier', range: '^1.0.0' }] } } },
    { id: 'supplier', descriptor: { frontend: { provides: [{ contract: 'demo.supplier', version: '1.0.0' }] } } },
    { id: 'tab', descriptor: { frontend: { requires: [{ contract: 'demo.supplier', range: '^1.0.0' }] } } },
  ]
  const ordered = orderPluginsByContracts(records, (item) => reports.push(item))
  assert.deepEqual(ordered.map((record) => record.id), ['supplier', 'page', 'tab'])
  assert.equal(reports.length, 0)
})

test('contract dependency cycle is reported and does not drop plugins', () => {
  const reports = []
  const records = [
    { id: 'a', descriptor: { frontend: { provides: [{ contract: 'a' }], requires: [{ contract: 'b' }] } } },
    { id: 'b', descriptor: { frontend: { provides: [{ contract: 'b' }], requires: [{ contract: 'a' }] } } },
  ]
  const ordered = orderPluginsByContracts(records, (item) => reports.push(item))
  assert.equal(ordered.length, 2)
  assert.equal(reports[0].code, 'contract/dependency-cycle')
})

test('legacy requirements fill in missing names and preserve manifest version ranges', () => {
  const { contracts } = manifestSetup()
  const explicit = { contract: 'demo.supplier', range: '^2.0.0' }
  const extra = { contract: 'old', range: '*' }
  const result = inspectContractRequirements({
    descriptor: { frontend: { requires: [explicit] } }, contracts,
    extraRequires: [{ contract: explicit.contract, range: '*' }, extra, extra],
  })
  assert.deepEqual(result.missing, [extra])
  assert.deepEqual(result.incompatible.map(item => item.range), ['^2.0.0'])
})

// ---------- Release Version Parsing ----------

test('normalizeVersion accepts v-prefixed and optional suffixes', () => {
  assert.deepEqual(normalizeVersion('v1.2.3'), [1, 2, 3])
  assert.deepEqual(normalizeVersion('1.2.3-rc.1'), [1, 2, 3])
  assert.deepEqual(normalizeVersion('1.2.3+build.7'), [1, 2, 3])
  assert.equal(normalizeVersion('1.2'), null)
  assert.equal(normalizeVersion('latest'), null)
  assert.equal(normalizeVersion(undefined), null)
})

test('compareVersions orders numeric parts and ignores tag prefix', () => {
  assert.equal(compareVersions('v1.2.3', '1.2.3'), 0)
  assert.equal(compareVersions('1.10.0', '1.9.9'), 1)
  assert.equal(compareVersions('0.1.0', 'v0.1.1'), -1)
  assert.equal(compareVersions('invalid', '1.0.0'), 0)
})
