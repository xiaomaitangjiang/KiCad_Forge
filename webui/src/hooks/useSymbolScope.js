import { useState } from 'react'

export function useSymbolScope(packages, libraries, activePackageId, t) {
  const [selection, setSelection] = useState(null)
  const all = { key: 'all', label: t('matching.allLibraries'), params: {} }
  const packageNames = new Map(packages.map(pkg => [pkg.id, pkg.name]))
  const packageScopes = packages.map(pkg => ({
    key: `package:${pkg.id}`, label: pkg.name, params: { component_library_id: pkg.id },
  }))
  const libraryScopes = libraries.map(library => ({
    key: `library:${library.id}`,
    label: [packageNames.get(library.component_library_id), library.name].filter(Boolean).join(' / '),
    params: { library_id: library.id },
  }))
  const selected = selection ?? (activePackageId ? `package:${activePackageId}` : all.key)
  const scope = [all, ...packageScopes, ...libraryScopes].find(item => item.key === selected)
  return { all, scope, selected, packageScopes, libraryScopes, setSelection }
}

