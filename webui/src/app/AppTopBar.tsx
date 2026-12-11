import EscapeCutClearer from '../editing/EscapeCutClearer.tsx'
import TopBar from '../components/TopBar.tsx'
import { useDialogStore } from '../stores/dialogStore.ts'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'
import { useWorkbenchStore } from '../stores/workbenchStore.ts'

export default function AppTopBar() {
  const loading = useWorkbenchStore((s) => s.globalLoading)
  const controller = useWorkbenchStore()
  const activeGroupId = useWorkbenchStore((s) => s.center.activeGroupId)
  const activePage = useWorkbenchStore((s) => s.center.active)
  const activeLib = useSymbolBrowserStore((s) => s.activeWorkspaceId)
  const clearPendingCut = useSymbolBrowserStore((s) => s.clearPendingCut)
  const hasPendingCut = useDialogStore((s) => Boolean(s.pendingCut))

  return (
    <>
      <div id="loading" style={{ display: loading ? 'block' : 'none' }} />
      <EscapeCutClearer active={hasPendingCut} onClear={clearPendingCut} />
      <TopBar controller={controller} editScopeKey={`${activeLib}:${activeGroupId}:${activePage}`} />
    </>
  )
}
