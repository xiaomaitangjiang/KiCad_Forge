import { useShallow } from 'zustand/react/shallow'
import EscapeCutClearer from '../editing/EscapeCutClearer.tsx'
import TopBar from '../components/TopBar.tsx'
import { useDialogStore } from '../stores/dialogStore.ts'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'

function GlobalLoadingBar() {
  const loading = useWorkbenchStore((s) => s.globalLoading)
  return <div id="loading" style={{ display: loading ? 'block' : 'none' }} />
}

export default function AppTopBar() {
  const controller = useWorkbenchStore(useShallow(s => ({
    layout: s.layout,
    saveState: s.saveState,
    togglePrimarySidebar: s.togglePrimarySidebar,
    toggleAuxiliarySidebar: s.toggleAuxiliarySidebar,
    toggleBottomPanel: s.toggleBottomPanel,
    toggleCompactRows: s.toggleCompactRows,
    resetLayout: s.resetLayout,
    retrySave: s.retrySave,
  })))
  const activeGroupId = useWorkbenchStore((s) => s.center.activeGroupId)
  const activePage = useWorkbenchStore((s) => s.center.active)
  const activeLib = useSymbolBrowserStore((s) => s.activeWorkspaceId)
  const clearPendingCut = useSymbolBrowserStore((s) => s.clearPendingCut)
  const hasPendingCut = useDialogStore((s) => Boolean(s.pendingCut))

  return (
    <>
      <GlobalLoadingBar />
      <EscapeCutClearer active={hasPendingCut} onClear={clearPendingCut} />
      <TopBar controller={controller} editScopeKey={`${activeLib}:${activeGroupId}:${activePage}`} />
    </>
  )
}
