import type { LibraryScope, TypeMutation } from '../models/api-requests.ts'
import type { SymbolRow, SymbolSortBy, SymbolSortDir } from '../models/symbol-response.ts'
import type { ComponentLibrary, DuplicateMember, InstalledPlugin, Issue, SymbolLibrary, WorkspaceSettings } from '../models/workspace.ts'
import type { EditPlan, EditReceipt, HistoryEntry, HistoryReceipt } from '../editing/transfer.ts'
import { type ObjectSelection } from '../editing/selection-model.ts'
import { createEditRefreshCoordinator, type RefreshRequest } from '../lib/editRefresh.ts'
import { createStatusModel } from '../lib/desktopSession.ts'
import { type ComponentType } from '../lib/typeMetadata.ts'
import { createClassificationModel } from '../models/classification.ts'
import { createSymbolBrowser } from '../models/symbol-browser.ts'
import { type TrackedQueryOutcome } from '../queries/useWorkspaceQueries.ts'
import type { BottomProblem } from '../workbench/BottomPanel.tsx'

export interface EditHistory {
  canUndo: boolean
  canRedo: boolean
  undo: HistoryEntry | null
  redo: HistoryEntry | null
  entries: HistoryEntry[]
}

export interface ScrollRequest {
  id: string
  index?: number | null
  seq: number
}

type BrowserInstance = ReturnType<typeof createSymbolBrowser>
type StatusInstance = ReturnType<typeof createStatusModel>
type EditCoordInstance = ReturnType<typeof createEditRefreshCoordinator>
type ClassificationInstance = ReturnType<typeof createClassificationModel>
export type LibrariesTrackedOutcome = TrackedQueryOutcome<SymbolLibrary[]>

export interface SymbolBrowserStoreState {
  browserSnap: ReturnType<BrowserInstance['getSnapshot']>
  status: ReturnType<StatusInstance['getSnapshot']>
  editRefresh: ReturnType<EditCoordInstance['getSnapshot']>
  classification: ReturnType<ClassificationInstance['getSnapshot']>

  configReady: boolean
  compLibrariesReady: boolean
  librariesError: unknown
  compTypesLoading: boolean
  compTypesLoaded: boolean
  compTypesError: string | null
  compTypesStale: boolean

  editHistory: EditHistory
  scrollRequest: ScrollRequest | null
  classifyScopeSelection: string | null
  activeWorkspaceId: string

  loadConfig(): Promise<WorkspaceSettings | null>
  setSettings(next: WorkspaceSettings | ((prev: WorkspaceSettings) => WorkspaceSettings)): void
  loadCompLibraries(): Promise<ComponentLibrary[] | null>
  loadLibraries(): Promise<SymbolLibrary[] | null>
  loadLibrariesTracked(): Promise<LibrariesTrackedOutcome>
  loadPlugins(): Promise<InstalledPlugin[] | null>
  loadIssues(scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean }): Promise<Issue[] | null>
  loadStatus(): Promise<{ symbols: number; footprints: number } | null>
  loadStatusTracked(signal?: AbortSignal): Promise<ReturnType<StatusInstance['publish']>>
  beginHeartbeatStatus(): number | null
  publishHeartbeatStatus(event?: Parameters<StatusInstance['observeHeartbeat']>[0]): ReturnType<StatusInstance['observeHeartbeat']>
  reloadCompTypes(): Promise<{ status: string; types?: ComponentType[]; error?: string }>
  mutateCompType(payload: TypeMutation): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>

  currentSymbolQuery(q?: string, library?: string): ReturnType<BrowserInstance['getSnapshot']>['query']
  setSearch(q: string): void
  setTargetLib(library: string): void
  setFilter(type_id: string): void
  setIssueType(issue_type: string): void
  setIssueFilter(value: boolean | ((prev: boolean) => boolean)): void
  setSortBy(sort_by: SymbolSortBy): void
  setSortDir(sort_dir: SymbolSortDir): void
  toggleSort(col: SymbolSortBy): void
  loadSymbols(q?: string, library?: string): Promise<SymbolRow[] | null>
  loadSymbolsTracked(q?: string, library?: string): ReturnType<BrowserInstance['refresh']>
  refreshSymbols(q?: string, library?: string): Promise<SymbolRow[] | null>
  scrollToSymbol(id: string, index?: number | null): void
  clearSymbolSelection(): void
  selectSymbol: BrowserInstance['select']
  replaceSelection(next: ObjectSelection): void

  refreshEditHistory(): Promise<{ status: 'published' } | { status: 'failed'; error: string }>
  clearPendingCut(): void
  beforePasteCommit(): void
  onPasteCommitted(result: EditReceipt, plan: EditPlan | null): void
  afterHistoryApply(outcome: HistoryReceipt): Promise<void>
  runEditRefresh(request: RefreshRequest): Promise<unknown>
  retryEditRefresh(): Promise<unknown> | undefined
  dismissEditRefresh(): void

  switchWorkspace(id: string): Promise<void>
  selectLibrary(libId: string): Promise<void>
  locateSymbol(target: { symbolId: string; libraryId?: string; componentLibraryId?: string }, signal?: AbortSignal): Promise<void>
  locateDuplicate(member: DuplicateMember, signal: AbortSignal): Promise<void>
  checkCorrespondence(): Promise<void>
  selectProblem(problem: BottomProblem): Promise<void>
  filterProblemsInList(issueCode?: string): void
  selectAllSymbols(): void
  selectIssues(): void
  runAutoMatch(): void
  selectType(id: string): void
  selectUnclassified(): void
  viewUnclassifiedInScope(scopeParams: LibraryScope): void
  selectIssueType(code: string): void
  clearTypeFilter(): void
  clearIssueFilter(): void
  clearLibraryFilter(): void
  clearSearch(): void
  openSettings(): void

  confirmDeleteLib(deleteFile: boolean): Promise<void>
  deleteSymbol(sym: SymbolRow): Promise<void>
  togglePluginEnabled(plugin: InstalledPlugin): Promise<void>
  saveComponentType(payload: TypeMutation): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>
  removeComponentType(item: ComponentType): Promise<{ ok: boolean; id?: string; busy?: boolean; blocked?: boolean; error?: string; references?: number; refreshError?: string }>

  setClassifyScopeSelection(key: string | null): void
  openClassify(): void
  closeClassifyScope(): void
  closeClassifyResult(): boolean
  runClassify(scope: { key: string; label: string; params: LibraryScope } | undefined): Promise<void>
  refreshClassifyViews(restart?: boolean): Promise<unknown>

  activateRuntime(): void
  deactivateRuntime(): void
}
