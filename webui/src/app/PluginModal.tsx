import { createPortal } from 'react-dom'
import { Modal } from '../components/Dialog.tsx'

export default function PluginModal(props: React.ComponentProps<typeof Modal>) {
  const container = document.getElementById('app-modal-root')
  return container ? createPortal(<Modal {...props} />, container) : null
}
