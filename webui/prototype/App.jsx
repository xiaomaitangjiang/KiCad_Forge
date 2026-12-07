import React, { useCallback, useEffect, useMemo, useState, useSyncExternalStore } from 'react'
import { bindUseSnapshot } from '../src/plugin-host/model.ts'
import { createResourceModel } from '../src/models/resource.ts'
import { PluginTabs } from '../src/components/PluginSlot.tsx'
import { SlotOutlet } from '../src/plugin-host/slot-host.ts'

function RapidSwitchProbe() {
  const [symbolId, setSymbolId] = useState('A')
  const model = useMemo(
    () =>
      createResourceModel({
        load: async ({ id, delay }) => {
          await new Promise((resolve) => setTimeout(resolve, delay))
          return id
        },
      }),
    [],
  )
  const useSnapshot = useMemo(() => bindUseSnapshot(useSyncExternalStore), [])
  useEffect(() => {
    model.request(symbolId, { id: symbolId, delay: symbolId === 'A' ? 400 : 25 })
    return () => model.dispose(symbolId)
  }, [model, symbolId])
  const snapshot = useSnapshot(model.get(symbolId))
  return (
    <div data-testid="rapid-probe">
      <button data-testid="rapid-switch" onClick={() => setSymbolId((value) => (value === 'A' ? 'B' : 'A'))}>
        切换符号
      </button>
      <span data-testid="rapid-result">{symbolId}:{snapshot.status}:{snapshot.data ?? ''}</span>
    </div>
  )
}


function useSlotVersion(host, key) {
  const subscribe = useCallback((callback) => host.subscribe(key, callback), [host, key])
  const getSnapshot = useCallback(() => host.getVersion(key), [host, key])
  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot)
}

function PluginRow({ plugin, onToggle, busy }) {
  const active = plugin.enabled && plugin.status === 'active'
  return (
    <div className="plugin-row">
      <div>
        <strong>{plugin.name}</strong>
        <span className="muted"> · {plugin.id} · {plugin.status}</span>
        {plugin.error ? <div className="error">{plugin.error}</div> : null}
      </div>
      <button disabled={busy} onClick={() => onToggle(plugin.id, !plugin.enabled)}>
        {plugin.enabled ? '停用' : '启用'}
      </button>
      <span className={active ? 'dot ok' : 'dot'} />
    </div>
  )
}

export default function App({ host, loader }) {
  const plugins = useSyncExternalStore(loader.subscribe, loader.getSnapshot, loader.getSnapshot)
  useSlotVersion(host, 'demo.prototype.page')
  useSlotVersion(host, 'demo.prototype.aux')
  useSlotVersion(host, 'demo.supply.tabs')
  const [busy, setBusy] = React.useState('')

  const counts = {
    root: host.count('root'), page: host.count('demo.prototype.page'),
    aux: host.count('demo.prototype.aux'), tabs: host.count('demo.supply.tabs'),
  }

  async function toggle(id, enabled) {
    setBusy(id)
    try {
      await loader.setEnabled(id, enabled)
    } finally {
      setBusy('')
    }
  }

  return (
    <div className="page">
      <header>
        <h1>KiCad Forge · 插件原型</h1>
        <div className="muted">
          React {React.version} · root {counts.root} · page {counts.page} · aux {counts.aux} · tabs {counts.tabs}
        </div>
      </header>
      <aside>
        <h2>插件</h2>
        {plugins.map((plugin) => (
          <PluginRow key={plugin.id} plugin={plugin} busy={busy === plugin.id} onToggle={toggle} />
        ))}
        <h2>诊断</h2>
        <pre className="diagnostics">
          {host.diagnostics.length
            ? host.diagnostics.map((item) => `${item.code}: ${item.message}`).join('\n')
            : '无'}
        </pre>
      </aside>
      <main>
        <section className="kf-card" data-testid="slot-demo">
          <h3>六插槽演示</h3>
          <div data-testid="slot-sidebar">
            <SlotOutlet host={host} slot="sidebar.section" ownerProps={{ workspaceId: 'ws-1' }} />
          </div>
          <div data-testid="slot-toolbar">
            <SlotOutlet host={host} slot="toolbar.action" ownerProps={{ workspaceId: 'ws-1' }} />
          </div>
          <div data-testid="slot-card">
            <SlotOutlet host={host} slot="card.accessory"
              ownerProps={{ workspaceId: 'ws-1', symbolId: 'A', selected: true }} />
          </div>
          <PluginTabs host={host} slot="inspector.tab"
            ownerProps={{ workspaceId: 'ws-1', symbolId: 'A' }} defaultLabel="详情">
            <div data-testid="inspector-default">默认检查器内容</div>
          </PluginTabs>
          <div data-testid="slot-contextmenu">
            <SlotOutlet host={host} slot="contextmenu.item"
              ownerProps={{ workspaceId: 'ws-1', targetKind: 'symbol', symbolId: 'A' }} />
          </div>
          <div data-testid="slot-settings">
            <SlotOutlet host={host} slot="settings.section" ownerProps={{ workspaceId: 'ws-1' }} />
          </div>
          <RapidSwitchProbe />
        </section>
        <SlotOutlet host={host} slot="root" />
      </main>
    </div>
  )
}
