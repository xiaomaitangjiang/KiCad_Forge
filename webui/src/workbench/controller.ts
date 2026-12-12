import { MAX_CENTER_GROUPS, MAX_CENTER_GROUP_DEPTH, createCenterNavigation, leafDepth, pageViewId, type CenterState, type Direction, type Sizes } from '../workbench/center-tree.ts'
import { WORKBENCH_LIMITS, createDefaultWorkbenchLayout, type WorkbenchLayout } from '../workbench/layout.ts'

export function readInitialDark(): boolean {
  try {
    return typeof localStorage !== 'undefined' && localStorage.getItem('kf-dark') === '1'
  } catch {
    return false
  }
}

export function clampDimension(panel: keyof typeof WORKBENCH_LIMITS, value: number, fallback: number): number {
  const limit = WORKBENCH_LIMITS[panel]
  return Number.isFinite(value) ? Math.round(Math.min(limit.max, Math.max(limit.min, value))) : fallback
}

export function sanitizeViewId(value: string | null | undefined, fallback: string): string {
  if (typeof value === 'string') {
    const trimmed = value.trim()
    if (trimmed && trimmed.length <= 128) return trimmed
  }
  return fallback
}

export interface WorkbenchStoreState {
  layout: WorkbenchLayout
  center: CenterState
  recovered: boolean
  hydrated: boolean
  saveState: 'idle' | 'saving' | 'saved' | 'error'
  saveError: string
  dark: boolean
  globalLoading: boolean
  pluginsReady: boolean

  hydrate(rawLayout: unknown): void
  setPrimaryWidth(width: number): void
  setAuxiliaryWidth(width: number): void
  setBottomHeight(height: number): void
  togglePrimarySidebar(): void
  toggleAuxiliarySidebar(): void
  toggleBottomPanel(): void
  toggleCompactRows(): void
  setPrimaryActiveView(viewId: string): void
  setBottomActiveView(viewId: string): void
  openBottomPanel(viewId?: string): void
  resetLayout(): void
  retrySave(): void

  selectPage(key: string, groupId?: string): void
  selectView(viewId: string, groupId?: string): void
  ensureHomeOpen(): void
  closePage(key: string, groupId?: string): void
  backPage(groupId?: string): void
  pruneViews(viewIds: string[]): void
  selectInGroup(groupId: string, key: string): void
  activateGroup(groupId: string): void
  splitGroup(direction: Direction): void
  movePage(key: string, groupId: string): void
  moveNext(): void
  resizeGroup(groupId: string, size: number): void
  resizeGroups(sizes: Sizes): void

  toggleDark(): void
  syncDarkFromStorage(): void
  setGlobalLoading(loading: boolean): void
  setPluginsReady(ready: boolean): void
  activatePersistence(): void
  resetWorkbench(): void
}

export function initialState() {
  const center = createCenterNavigation()
  const layout = createDefaultWorkbenchLayout()
  return {
    layout,
    center,
    recovered: false,
    hydrated: false,
    saveState: 'idle' as const,
    saveError: '',
    dark: readInitialDark(),
    globalLoading: false,
    pluginsReady: false,
  }
}

export function buildCenterView(store: WorkbenchStoreState) {
  const state = store.center
  const activeGroup = state.groups.find((group) => group.id === state.activeGroupId) || state.groups[0]
  return {
    ...state,
    viewId: pageViewId(activeGroup?.active ?? null),
    canBack: state.index > 0,
    activeGroup,
    groupCount: state.groups.length,
    canSplit: state.groups.length < MAX_CENTER_GROUPS
      && leafDepth(state.tree, state.activeGroupId) < MAX_CENTER_GROUP_DEPTH,
    canMoveNext: state.groups.length > 1 && Boolean(activeGroup?.active),
    hydrated: store.hydrated,
    select: store.selectPage,
    selectView: store.selectView,
    ensureHomeOpen: store.ensureHomeOpen,
    close: store.closePage,
    back: store.backPage,
    prune: store.pruneViews,
    selectInGroup: store.selectInGroup,
    activateGroup: store.activateGroup,
    splitGroup: store.splitGroup,
    movePage: store.movePage,
    moveNext: store.moveNext,
    resizeGroup: store.resizeGroup,
    resizeGroups: store.resizeGroups,
  }
}

export type WorkbenchController = Pick<
  WorkbenchStoreState,
  | 'layout'
  | 'recovered'
  | 'hydrated'
  | 'saveState'
  | 'saveError'
  | 'setPrimaryWidth'
  | 'setAuxiliaryWidth'
  | 'setBottomHeight'
  | 'togglePrimarySidebar'
  | 'toggleAuxiliarySidebar'
  | 'toggleBottomPanel'
  | 'toggleCompactRows'
  | 'setPrimaryActiveView'
  | 'setBottomActiveView'
  | 'openBottomPanel'
  | 'resetLayout'
  | 'retrySave'
>

export type CenterController = ReturnType<typeof buildCenterView>
