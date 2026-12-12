import { usePluginEntries } from '../hooks/usePluginEntries.ts'
import React, { useEffect, useState } from 'react'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { PluginEntry, SlotOutlet } from '../plugin-host/slot-host.ts'
import { Tabs } from '../ui/Tabs.tsx'

type SlotProps = {slot: string; ownerProps?: object; host?: typeof appPluginRuntime.host}

export function PluginSections({ slot, ownerProps = {}, host = appPluginRuntime.host }: SlotProps) {
  const entries = usePluginEntries(slot, host)
  return entries.map((entry, index) => {
    const key = entry.options.key ?? entry.options.id ?? `${slot}:${index}`
    return (
      <section className="section plugin-section" key={key}>
        {entry.options.label ? <div className="section-title">{entry.options.label}</div> : null}
        <PluginEntry host={host} slot={slot} entry={entry} ownerProps={ownerProps} />
      </section>
    )
  })
}

export function PluginSlot({ slot, ownerProps = {}, host = appPluginRuntime.host }: SlotProps) {
  return <SlotOutlet host={host} slot={slot} ownerProps={ownerProps} />
}

export function PluginEntries({ slot, ownerProps = {}, host = appPluginRuntime.host }: SlotProps) {
  const entries = usePluginEntries(slot, host)
  return entries.map((entry, index) => (
    <PluginEntry
      key={entry.options.key ?? entry.options.id ?? `${slot}:${index}`}
      host={host}
      slot={slot}
      entry={entry}
      ownerProps={ownerProps}
    />
  ))
}

/**
 * Inspector tabs: no plugin tabs means the existing inspector is rendered
 * untouched (no tab bar). With plugin tabs, the default tab keeps the current
 * content and each plugin tab renders with its own error boundary.
 */
export function PluginTabs({ slot, ownerProps = {}, defaultLabel = '详情', children, host = appPluginRuntime.host }: SlotProps & {defaultLabel?: string; children?: React.ReactNode}) {
  const entries = usePluginEntries(slot, host)
  const [active, setActive] = useState('__default__')

  useEffect(() => {
    if (active !== '__default__' && !entries.some((entry) => entry.options.key === active)) {
      setActive('__default__')
    }
  }, [active, entries])

  if (!entries.length) return children

  const activeEntry = entries.find((entry) => entry.options.key === active)
  return (
    <>
      <Tabs.Root
        value={active}
        onValueChange={(value) => { if (typeof value === 'string') setActive(value) }}
        render={<Tabs.List className="plugin-tabs" />}
      >
        <Tabs.Tab
          value="__default__"
          className={active === '__default__' ? 'active' : ''}
        >
          {defaultLabel}
        </Tabs.Tab>
        {entries.map((entry) => {
          const key = entry.options.key ?? entry.options.id
          return (
            <Tabs.Tab
              key={key}
              value={key}
              className={active === key ? 'active' : ''}
            >
              {entry.options.label ?? key}
            </Tabs.Tab>
          )
        })}
      </Tabs.Root>
      {activeEntry ? (
        <PluginEntry
          key={activeEntry.options.key ?? activeEntry.options.id}
          host={host}
          slot={slot}
          entry={activeEntry}
          ownerProps={ownerProps}
        />
      ) : (
        children
      )}
    </>
  )
}
