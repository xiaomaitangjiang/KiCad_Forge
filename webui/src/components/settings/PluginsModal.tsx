import Icon from '../../ui/Icon.tsx';
import type { InstalledPlugin } from '../../models/workspace.ts';
import { useTranslation } from 'react-i18next';
import { Modal } from '../Dialog.tsx';

// ---- Plugins Modal ----
// The legacy Python action interface is gone; this only manages plugin state.
export function PluginsModal({ plugins, onClose, onTogglePlugin }: { plugins: InstalledPlugin[]; onClose(): void; onTogglePlugin?(plugin: InstalledPlugin): void }) {
  const { t } = useTranslation()
  return (
    <Modal title={t('sidebar.plugins')} onClose={onClose}>
      {plugins.map((p,i)=>(
        <div key={i} className="plugin-card">
          <div className="plugin-icon">
            {p.icon_url?<img src={p.icon_url} alt={p.name} width="24" height="24" style={{objectFit:'contain'}}/>:
            <Icon name="package" size={24} />}
          </div>
          <div className="plugin-info">
            <div className="plugin-name">{p.name}</div>
            <div className="plugin-meta">{p.id} · v{p.version} · <span className={`status-${p.status}`}>{p.enabled === false ? 'disabled' : p.status}</span></div>
            {onTogglePlugin && (
              <button className="btn-ghost" data-testid={`plugin-toggle-${p.id}`}
                style={{ padding: '3px 10px', fontSize: 11, marginTop: 6 }}
                onClick={() => onTogglePlugin(p)}>
                {p.enabled === false ? t('plugin.enable') : t('plugin.disable')}
              </button>
            )}
            {p.description && <div className="plugin-meta" style={{marginTop:2}}>{p.description}</div>}
          </div>
        </div>
      ))}
      {plugins.length===0 && <div style={{textAlign:'center',padding:30,color:'var(--text3)'}}>
        <Icon name="plugin" size={40} strokeWidth={1.5} opacity={0.3} />
        <p style={{marginTop:12}}>{t('plugin.noPlugins')}</p>
        <p style={{fontSize:11}}>{t('plugin.pluginHint')}</p>
      </div>}
    </Modal>
  )
}
