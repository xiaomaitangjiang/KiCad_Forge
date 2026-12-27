import { useTranslation } from 'react-i18next'
import type { InstalledPlugin, WorkspaceSettings } from '../../models/workspace.ts'
import { Modal } from '../Dialog.tsx'
import { PluginsPanel } from './PluginsPanel.tsx'

export function PluginsModal({ plugins, onClose, onTogglePlugin, loadPlugins, settings = {}, workspaceId = null }: {
  plugins: InstalledPlugin[]
  onClose(): void
  onTogglePlugin?(plugin: InstalledPlugin): void
  loadPlugins?(): void
  settings?: WorkspaceSettings
  workspaceId?: string | null
}) {
  const { t } = useTranslation()
  return <Modal title={t('sidebar.plugins')} onClose={onClose} className="plugins-modal">
    <PluginsPanel plugins={plugins} onTogglePlugin={onTogglePlugin} loadPlugins={loadPlugins}
      settings={settings} workspaceId={workspaceId} />
  </Modal>
}
