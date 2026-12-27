import { queryClient } from '../../lib/queryClient.ts'
import { useQuery } from '@tanstack/react-query'
import { useEffect, useState, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import { ToggleSwitch } from '../../ui/Switch.tsx'
import { PluginEntry } from '../../plugin-host/slot-host.ts'
import { appPluginRuntime } from '../../plugin-host/app-host.ts'
import type { Schema } from '../../plugin-host/plugin-types.ts'
import type { InstalledPlugin } from '../../models/workspace.ts'
import type { SettingsProps } from './useSettingsActions.ts'

interface Props extends Pick<SettingsProps, 'settings' | 'workspaceId'> {
  plugins: InstalledPlugin[]
  onTogglePlugin?(plugin: InstalledPlugin): void
  loadPlugins?(): void
  loader?: typeof appPluginRuntime.loader
  host?: typeof appPluginRuntime.host
}

function isZhLanguage(lang: string | undefined) {
  return Boolean(lang && /^zh\b/i.test(lang))
}

function localizedFieldText(
  zh: string | undefined,
  en: string | undefined,
  fallback: string | undefined,
  lang: string | undefined,
  defaultValue = '',
) {
  return (isZhLanguage(lang) ? (zh || fallback || en) : (en || fallback || zh)) || defaultValue
}

function localizedEnumLabel(field: Schema, option: unknown, lang: string | undefined) {
  const key = String(option)
  const entry = field.enumLabels?.[key]
  if (!entry) return key
  if (typeof entry === 'string') return entry
  return (isZhLanguage(lang) ? (entry.zh || entry.en) : (entry.en || entry.zh)) || key
}

const EMPTY_CONFIG: Record<string, unknown> = {}

function ConfigForm({ pluginId, schema, loader }: { pluginId: string; schema: Schema; loader: typeof appPluginRuntime.loader }) {
  const { t, i18n } = useTranslation()
  const configApi = loader.getConfigApi(pluginId)
  const subscribe = configApi ? (listener: () => void) => configApi.subscribe(listener) : () => () => {}
  const getSnapshot = () => configApi?.getSnapshot() ?? EMPTY_CONFIG
  const config = useSyncExternalStore(subscribe, getSnapshot, getSnapshot)
  const [saving, setSaving] = useState(false)
  const [saveError, setError] = useState('')
  const configRead = useQuery({
    queryKey: ['plugin-config', pluginId],
    queryFn: async () => { await configApi?.load(); return true },
    enabled: Boolean(configApi), gcTime: 0,
  }, queryClient)
  const error = saveError || configRead.error?.message
  if (!configApi) return null
  const update = async (key: string, value: unknown) => {
    setSaving(true)
    setError('')
    try { await configApi.set({ [key]: value }) }
    catch (cause) { setError(cause instanceof Error ? cause.message : String(cause)) }
    finally { setSaving(false) }
  }
  return <div className="plugin-config-form" aria-busy={saving}>
    {Object.entries(schema.properties ?? {}).map(([key, field]) => {
      const id = `plugin-config-${pluginId}-${key}`
      const label = localizedFieldText(field.title_zh, field.title_en, field.title, i18n.language, key)
      const description = localizedFieldText(field.description_zh, field.description_en, field.description, i18n.language)
      const value = config[key]
      return <label className="plugin-config-field" key={key} htmlFor={id}>
        <span>{label}</span>
        {field.type === 'boolean' ? (
          <ToggleSwitch
            id={id}
            checked={value === true}
            disabled={saving}
            ariaLabel={label}
            testId={`plugin-config-${key}`}
            label={value === true ? t('plugin.enabledShort') : t('plugin.disabledShort')}
            onCheckedChange={(checked) => void update(key, checked)}
          />
        ) : field.enum ? (
          <select id={id} className="kf-select" value={String(value ?? '')} disabled={saving}
            onChange={event => void update(key, event.target.value)}>
            {field.enum.map((option, index) => (
              <option key={index} value={String(option)}>{localizedEnumLabel(field, option, i18n.language)}</option>
            ))}
          </select>
        ) : <input id={id} className="kf-input" type={field.type === 'number' || field.type === 'integer' ? 'number' : 'text'}
          value={String(value ?? '')} disabled={saving}
          onChange={event => void update(key, field.type === 'number' || field.type === 'integer'
            ? Number(event.target.value) : event.target.value)} />}
        {description && <small>{description}</small>}
      </label>
    })}
    {error && <p className="settings-error-msg" role="alert">{error}</p>}
  </div>
}

export function PluginsPanel({ plugins, onTogglePlugin, loadPlugins, settings, workspaceId,
  loader = appPluginRuntime.loader, host = appPluginRuntime.host }: Props) {
  const { t } = useTranslation()
  const [openId, setOpenId] = useState<string | null>(null)
  const [error, setError] = useState('')
  const runtime = useSyncExternalStore(loader.subscribe, loader.getSnapshot, loader.getSnapshot)
  useEffect(() => { loadPlugins?.() }, [loadPlugins])
  const toggle = (plugin: InstalledPlugin) => {
    setError('')
    try { Promise.resolve(onTogglePlugin?.(plugin)).catch((cause: unknown) => setError(cause instanceof Error ? cause.message : String(cause))) }
    catch (cause) { setError(cause instanceof Error ? cause.message : String(cause)) }
  }
  return <div className="plugins-panel">
    <p className="settings-util-desc">{t('plugin.settingsHint')}</p>
    {error && <p className="settings-error-msg" role="alert">{error}</p>}
    {plugins.map(plugin => {
      const live = runtime.find(item => item.id === plugin.id)
      const enabled = live?.enabled ?? plugin.enabled !== false
      const descriptor = loader.getDescriptor(plugin.id)
      const schema = descriptor?.config?.schema ?? descriptor?.config
      const custom = loader.getSettingsEntry(plugin.id)
      const hasSettings = Boolean(schema || custom)
      const open = openId === plugin.id
      return <article key={plugin.id} className={`plugin-card${enabled ? '' : ' disabled'}`} data-testid={`plugin-card-${plugin.id}`}>
        <div className="plugin-identity">
          <div className="plugin-icon">{plugin.icon_url
            ? <img src={plugin.icon_url} alt="" width="24" height="24" />
            : <Icon name="package" size={24} />}</div>
          <div className="plugin-info">
            <div className="plugin-name">{plugin.name}</div>
            <div className="plugin-meta">{plugin.id} · v{plugin.version}</div>
            {plugin.description && <div className="plugin-meta">{plugin.description}</div>}
            {live?.error && <div className="plugin-meta plugin-error">{live.error}</div>}
          </div>
        </div>
        <div className="plugin-state">
          <span className={`plugin-status-pill ${enabled ? 'enabled' : 'disabled'}`}>
            {enabled ? t('plugin.enabledShort') : t('plugin.disabledShort')}
          </span>
        </div>
        <div className="plugin-operations">
          {onTogglePlugin && (
            <ToggleSwitch
              checked={enabled}
              ariaLabel={`${enabled ? t('plugin.disable') : t('plugin.enable')} ${plugin.name}`}
              testId={`plugin-toggle-${plugin.id}`}
              onCheckedChange={() => toggle(plugin)}
            />
          )}
          {hasSettings && <button type="button" className="btn btn-sm" data-testid={`plugin-open-settings-${plugin.id}`}
            aria-expanded={open} onClick={() => setOpenId(open ? null : plugin.id)}>{t('plugin.settings')}</button>}
        </div>
        {open && <div className="plugin-settings-body" data-testid={`plugin-settings-${plugin.id}`}>
          {schema && <ConfigForm pluginId={plugin.id} schema={schema} loader={loader} />}
          {custom && <PluginEntry host={host} slot="settings.section" entry={custom}
            ownerProps={{ settings, workspaceId: workspaceId || null }} />}
        </div>}
      </article>
    })}
    {plugins.length === 0 && <div className="plugins-empty">
      <Icon name="plugin" size={40} strokeWidth={1.5} />
      <p>{t('plugin.noPlugins')}</p><p className="settings-util-desc">{t('plugin.pluginHint')}</p>
    </div>}
  </div>
}
