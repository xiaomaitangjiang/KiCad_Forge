import type { LibraryScope } from '../models/api-requests.ts'
import type { ComponentLibrary, SymbolLibrary } from '../models/workspace.ts'
export interface SymbolScope { key: string; label: string; params: LibraryScope }
import { useMemo, useState } from 'react'

function labelDistinctScopes(scopes: (SymbolScope & { id: string; source?: string })[]) {
  const counts = new Map()
  for (const { label } of scopes) counts.set(label, (counts.get(label) ?? 0) + 1)
  const labeled = scopes.map(({ source, id, ...scope }) => ({
    ...scope, label: counts.get(scope.label) > 1 ? `${scope.label} (${source || id})` : scope.label,
  }))
  const displayed = new Map()
  for (const { label } of labeled) displayed.set(label, (displayed.get(label) ?? 0) + 1)
  return labeled.map((scope, index) => displayed.get(scope.label) > 1
    ? { ...scope, label: `${scope.label} (${scopes[index].id})` } : scope)
}

export function useSymbolScope(packages: ComponentLibrary[], libraries: SymbolLibrary[], activePackageId: string | null, t: (key: string) => string, activeLibraryId = '') {
  const [selection, setSelection] = useState<string | null>(null)
  const allLabel = t('matching.allLibraries')
  const all = useMemo<SymbolScope>(() => ({ key: 'all', label: allLabel, params: {} }), [allLabel])
  const { packageScopes, libraryScopes } = useMemo(() => {
    const packageNames = new Map(packages.map(pkg => [pkg.id, pkg.name]))
    return {
      packageScopes: labelDistinctScopes(packages.map(pkg => ({
        key: `package:${pkg.id}`, label: pkg.name, params: { component_library_id: pkg.id },
        id: pkg.id, source: pkg.symbol_path,
      }))),
      libraryScopes: labelDistinctScopes(libraries.map(library => ({
        key: `library:${library.id}`,
        label: [packageNames.get(library.component_library_id), library.name].filter(Boolean).join(' / '),
        params: { library_id: library.id }, id: library.id, source: library.file_path,
      }))),
    }
  }, [packages, libraries])
  const selected = selection ?? (activeLibraryId ? `library:${activeLibraryId}`
    : activePackageId ? `package:${activePackageId}` : all.key)
  const scope = [all, ...packageScopes, ...libraryScopes].find(item => item.key === selected)
  return { all, scope, selected, packageScopes, libraryScopes, setSelection }
}
