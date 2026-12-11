import { create } from 'zustand'
import i18next from 'i18next'
import { api } from '../api.ts'
import {
  CENTER_HOME,
  MAX_CENTER_GROUPS,
  MAX_CENTER_GROUP_DEPTH,
  centerNavigationReducer,
  createCenterNavigation,
  leafDepth,
  pageViewId,
  serializeCenterState,
  viewPageKey,
  type CenterState,
  type Direction,
  type Sizes,
} from '../workbench/center-tree.ts'
import {
  WORKBENCH_LAYOUT_KEY,
  WORKBENCH_LIMITS,
  WORKBENCH_WORKSPACE_VIEW,
  createDefaultWorkbenchLayout,
  parseWorkbenchLayout,
  serializeWorkbenchLayout,
  type WorkbenchLayout,
} from '../workbench/layout.ts'
import { notify } from './dialogStore.ts'

const SAVE_DELAY_MS = 300

function readInitialDark(): boolean {
  try {
    return typeof localStorage !== 'undefined' && localStorage.getItem('kf-dark') === '1'
  } catch {
    return false
  }
}

function clampDimension(panel: keyof typeof WORKBENCH_LIMITS, value: number, fallback: number): number {
  const limit = WORKBENCH_LIMITS[panel]
  return Number.isFinite(value) ? Math.round(Math.min(limit.max, Math.max(limit.min, value))) : fallback
}

function sanitizeViewId(value: string | null | undefined, fallback: string): string {
  if (typeof value === 'string') {
    const trimmed = value.trim()
    if (trimmed && trimmed.length <= 128) return trimmed
  }
  return fallback
}

let persistTimer: ReturnType<typeof setTimeout> | null = null
let pendingPayload: string | null = null
let persistChain: Promise<void> = Promise.resolve()
let storeActive = true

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

function writePayload(payload: string) {
  pendingPayload = payload
  persistChain = persistChain.catch(() => {}).then(async () => {
    if (!storeActive || pendingPayload !== payload) return
    useWorkbenchStore.setState({ saveState: 'saving' })
    try {
      await api.saveConfig({ [WORKBENCH_LAYOUT_KEY]: payload }, { silent: true })
      if (!storeActive) return
      if (pendingPayload === payload) {
        pendingPayload = null
        useWorkbenchStore.setState({ saveState: 'saved', saveError: '' })
      }
    } catch (error) {
      if (!storeActive) return
      useWorkbenchStore.setState({
        saveState: 'error',
        saveError: error instanceof Error ? error.message : String(error),
      })
    }
  })
}

function schedulePersist(layout: WorkbenchLayout) {
  const payload = serializeWorkbenchLayout(layout)
  pendingPayload = payload
  if (persistTimer) clearTimeout(persistTimer)
  persistTimer = setTimeout(() => {
    persistTimer = null
    writePayload(payload)
  }, SAVE_DELAY_MS)
}

function initialState() {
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

export const useWorkbenchStore = create<WorkbenchStoreState>((set, get) => {
  function commitLayout(updater: (previous: WorkbenchLayout) => WorkbenchLayout) {
    const previous = get().layout
    const next = updater(previous)
    if (next === previous) return
    set({ layout: next })
    schedulePersist(next)
  }

  function dispatchCenter(action: Parameters<typeof centerNavigationReducer>[1], persist = true) {
    const prevCenter = get().center
    const nextCenter = centerNavigationReducer(prevCenter, action)
    if (nextCenter === prevCenter) return
    const nextSerialized = serializeCenterState(nextCenter)
    const prevLayout = get().layout
    const centerChanged = JSON.stringify(prevLayout.center) !== JSON.stringify(nextSerialized)
    if (centerChanged) {
      const nextLayout: WorkbenchLayout = { ...prevLayout, center: nextSerialized }
      set({ center: nextCenter, layout: nextLayout })
      if (persist && get().hydrated) schedulePersist(nextLayout)
    } else {
      set({ center: nextCenter })
    }
  }

  return {
    ...initialState(),

    hydrate(rawLayout: unknown) {
      if (get().hydrated) return
      const parsed = parseWorkbenchLayout(rawLayout)
      const nextCenter = centerNavigationReducer(get().center, {
        type: 'hydrate',
        state: parsed.layout.center,
      })
      set({
        layout: parsed.layout,
        center: nextCenter,
        recovered: parsed.recovered,
        hydrated: true,
      })
      if (parsed.recovered) {
        notify(i18next.t('workbench.layoutRecovered'))
      }
    },

    setPrimaryWidth(width: number) {
      commitLayout((previous) => {
        const clamped = clampDimension('primary', width, previous.primarySidebar.width)
        if (clamped === previous.primarySidebar.width) return previous
        return { ...previous, primarySidebar: { ...previous.primarySidebar, width: clamped } }
      })
    },

    setAuxiliaryWidth(width: number) {
      commitLayout((previous) => {
        const clamped = clampDimension('auxiliary', width, previous.auxiliarySidebar.width)
        if (clamped === previous.auxiliarySidebar.width) return previous
        return { ...previous, auxiliarySidebar: { ...previous.auxiliarySidebar, width: clamped } }
      })
    },

    setBottomHeight(height: number) {
      commitLayout((previous) => {
        const clamped = clampDimension('bottom', height, previous.bottomPanel.height)
        if (clamped === previous.bottomPanel.height) return previous
        return { ...previous, bottomPanel: { ...previous.bottomPanel, height: clamped } }
      })
    },

    togglePrimarySidebar() {
      commitLayout((previous) => ({
        ...previous,
        primarySidebar: { ...previous.primarySidebar, visible: !previous.primarySidebar.visible },
      }))
    },

    toggleAuxiliarySidebar() {
      commitLayout((previous) => ({
        ...previous,
        auxiliarySidebar: { ...previous.auxiliarySidebar, visible: !previous.auxiliarySidebar.visible },
      }))
    },

    toggleBottomPanel() {
      commitLayout((previous) => ({
        ...previous,
        bottomPanel: { ...previous.bottomPanel, visible: !previous.bottomPanel.visible },
      }))
    },

    toggleCompactRows() {
      commitLayout((previous) => ({ ...previous, compactRows: !previous.compactRows }))
    },

    setPrimaryActiveView(viewId: string) {
      const nextView = sanitizeViewId(viewId, WORKBENCH_WORKSPACE_VIEW)
      commitLayout((previous) => {
        if (previous.primarySidebar.activeViewId === nextView) return previous
        return { ...previous, primarySidebar: { ...previous.primarySidebar, activeViewId: nextView } }
      })
    },

    setBottomActiveView(viewId: string) {
      const normalized = viewId === 'output' ? 'tasks' : sanitizeViewId(viewId, 'tasks')
      commitLayout((previous) => {
        if (previous.bottomPanel.activeViewId === normalized) return previous
        return { ...previous, bottomPanel: { ...previous.bottomPanel, activeViewId: normalized } }
      })
    },

    openBottomPanel(viewId?: string) {
      commitLayout((previous) => {
        const nextView = typeof viewId === 'string' && viewId
          ? (viewId === 'output' ? 'tasks' : sanitizeViewId(viewId, previous.bottomPanel.activeViewId))
          : previous.bottomPanel.activeViewId
        if (previous.bottomPanel.visible && previous.bottomPanel.activeViewId === nextView) return previous
        return { ...previous, bottomPanel: { ...previous.bottomPanel, visible: true, activeViewId: nextView } }
      })
    },

    resetLayout() {
      if (persistTimer) clearTimeout(persistTimer)
      persistTimer = null
      const nextLayout = createDefaultWorkbenchLayout()
      const nextCenter = createCenterNavigation()
      set({ layout: nextLayout, center: nextCenter, recovered: false })
      writePayload(serializeWorkbenchLayout(nextLayout))
    },

    retrySave() {
      if (pendingPayload) writePayload(pendingPayload)
      else writePayload(serializeWorkbenchLayout(get().layout))
    },

    selectPage(key: string, groupId?: string) {
      dispatchCenter({ type: 'select', key, groupId })
    },

    selectView(viewId: string, groupId?: string) {
      dispatchCenter({ type: 'select', key: viewPageKey(viewId), groupId })
    },

    ensureHomeOpen() {
      dispatchCenter({ type: 'select', key: CENTER_HOME })
    },

    closePage(key: string, groupId?: string) {
      dispatchCenter({ type: 'close', key, groupId })
    },

    backPage(groupId?: string) {
      dispatchCenter({ type: 'back', groupId })
    },

    pruneViews(viewIds: string[]) {
      dispatchCenter({ type: 'prune', viewIds })
    },

    selectInGroup(groupId: string, key: string) {
      dispatchCenter({ type: 'select', groupId, key })
    },

    activateGroup(groupId: string) {
      dispatchCenter({ type: 'activate-group', groupId })
    },

    splitGroup(direction: Direction) {
      dispatchCenter({ type: 'split', direction })
    },

    movePage(key: string, groupId: string) {
      dispatchCenter({ type: 'move-page', key, groupId })
    },

    moveNext() {
      dispatchCenter({ type: 'move-next' })
    },

    resizeGroup(groupId: string, size: number) {
      dispatchCenter({ type: 'resize-group', groupId, size })
    },

    resizeGroups(sizes: Sizes) {
      dispatchCenter({ type: 'resize-groups', sizes })
    },

    toggleDark() {
      const next = !get().dark
      try {
        if (typeof localStorage !== 'undefined') localStorage.setItem('kf-dark', next ? '1' : '0')
      } catch {
        // ignore storage errors in restricted environments
      }
      set({ dark: next })
    },

    syncDarkFromStorage() {
      set({ dark: readInitialDark() })
    },

    setGlobalLoading(loading: boolean) {
      if (get().globalLoading !== loading) set({ globalLoading: loading })
    },

    setPluginsReady(ready: boolean) {
      if (get().pluginsReady !== ready) set({ pluginsReady: ready })
    },

    activatePersistence() {
      storeActive = true
    },

    resetWorkbench() {
      storeActive = false
      if (persistTimer) clearTimeout(persistTimer)
      persistTimer = null
      pendingPayload = null
      set(initialState())
    },
  }
})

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
