import { useTypeMap, useLibrariesQuery } from '../queries/useWorkspaceQueries.ts'
import { useMemo } from 'react'
import Inspector from '../components/Inspector.tsx'
import { useSymbolBrowserStore } from '../stores/symbolBrowserStore.ts'

export default function AppInspector() {
  const selected = useSymbolBrowserStore((s) => s.browserSnap.selected)
  const selectionCount = useSymbolBrowserStore((s) => s.browserSnap.selection.ids.length)
  const clearSymbolSelection = useSymbolBrowserStore((s) => s.clearSymbolSelection)
  const deleteSymbol = useSymbolBrowserStore((s) => s.deleteSymbol)
  const refreshSymbols = useSymbolBrowserStore((s) => s.refreshSymbols)
  const typeMap = useTypeMap()
  const workspaceId = useSymbolBrowserStore((s) => s.activeWorkspaceId)
  const libraries = useLibrariesQuery()

  const libraryNames = useMemo(() => {
    const map: Record<string, string> = {}
    libraries.forEach((lib) => { map[lib.id] = lib.name })
    return map
  }, [libraries])

  return (
    <Inspector
      selected={selected}
      selectionCount={selectionCount}
      onClearSelection={clearSymbolSelection}
      onDeleteSymbol={deleteSymbol}
      onRefresh={refreshSymbols}
      typeMap={typeMap}
      workspaceId={workspaceId}
      libraryNames={libraryNames}
    />
  )
}
