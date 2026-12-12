import type { ObjectSelection } from '../../editing/selection-model.ts';
import type { SymbolRow, SymbolSortBy, SymbolSortDir } from '../../models/symbol-response.ts';
import type { TypeMap } from '../../lib/typeMetadata.ts';
export interface ScrollRequest { id: string; index?: number | null; seq?: number }
export interface TableProps {
  symbols?: SymbolRow[]
  pagination?: {
    total: number
    key?: string | null
    snapshotEpoch: number
    rowAt(index: number): SymbolRow | undefined
    loadWindow?(start: number, end: number, pinned?: string | null): unknown
  }
  selection: ObjectSelection
  onSelect?(row: SymbolRow, options: { mode: 'single' | 'range' | 'toggle'; index: number }): void
  onClearSelection?(): void
  filter?: string
  issueFilter?: boolean
  hasLibraryFilter?: boolean
  search?: string
  sortBy?: SymbolSortBy
  sortDir?: SymbolSortDir
  onToggleSort?(col: SymbolSortBy): void
  compact?: boolean
  typeMap?: TypeMap
  workspaceId?: string
  libraryNames?: Record<string, string>
  pendingCutIds?: ReadonlySet<string>
  loading?: boolean
  error?: Error | null
  onRetry?(): void
  onCommandResult?(result: unknown): void
  onOpenSettings?(): void
  onClearFilters?(): void
  onClearSearch?(): void
  scrollRequest?: ScrollRequest | null
}
