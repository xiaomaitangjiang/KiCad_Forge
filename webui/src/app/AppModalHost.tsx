import type { ComponentProps } from 'react'
import { ClassifyResultModal, ClassifyScopeModal, ConfirmDialog, DeleteLibraryModal,
  ImportingModal, PluginsModal } from '../components/Modals.ts'
import AutoFootprintMatchModal from '../components/AutoFootprintMatchModal.tsx'
import DuplicateScanModal from '../components/DuplicateScanModal.tsx'
import PasteTargetDialog from '../components/PasteTargetDialog.tsx'
import EditRefreshNotice from '../editing/EditRefreshNotice.tsx'

interface Props {
  toast: string
  notice: ComponentProps<typeof EditRefreshNotice>
  onImportDone(): void
  duplicates: ComponentProps<typeof DuplicateScanModal> | null
  scope: ComponentProps<typeof ClassifyScopeModal> | null
  classification: ComponentProps<typeof ClassifyResultModal> | null
  autoMatch: ComponentProps<typeof AutoFootprintMatchModal> | null
  paste: ComponentProps<typeof PasteTargetDialog> | null
  plugins: ComponentProps<typeof PluginsModal> | null
  confirm: ComponentProps<typeof ConfirmDialog> | null
  deleteLibrary: ComponentProps<typeof DeleteLibraryModal> | null
}

export default function AppModalHost({ toast, notice, onImportDone, duplicates, scope,
  classification, autoMatch, paste, plugins, confirm, deleteLibrary }: Props) {
  return (
    <>
      <div id="toast" className={toast ? 'show' : ''}>{toast}</div>
      <EditRefreshNotice {...notice} />
      <ImportingModal onDone={onImportDone} />
      {duplicates && <DuplicateScanModal {...duplicates} />}
      {scope && <ClassifyScopeModal {...scope} />}
      {classification && <ClassifyResultModal {...classification} />}
      {autoMatch && <AutoFootprintMatchModal {...autoMatch} />}
      {paste && <PasteTargetDialog {...paste} />}
      {plugins && <PluginsModal {...plugins} />}
      {confirm && <ConfirmDialog {...confirm} />}
      {deleteLibrary && <DeleteLibraryModal {...deleteLibrary} />}
    </>
  )
}
