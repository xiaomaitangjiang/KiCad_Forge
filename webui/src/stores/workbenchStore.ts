import { create } from 'zustand'
import i18next from 'i18next'
import { CENTER_HOME, centerNavigationReducer, createCenterNavigation, serializeCenterState, viewPageKey, type Direction, type Sizes } from '../workbench/center-tree.ts'
import { WORKBENCH_WORKSPACE_VIEW, createDefaultWorkbenchLayout, parseWorkbenchLayout, serializeWorkbenchLayout, type WorkbenchLayout } from '../workbench/layout.ts'
import { notify } from './dialogStore.ts'
import { type WorkbenchStoreState, initialState, clampDimension, sanitizeViewId, readInitialDark } from '../workbench/controller.ts'
import { createPersistence } from '../workbench/persistence.ts'

export { buildCenterView, type WorkbenchController, type CenterController, type WorkbenchStoreState } from '../workbench/controller.ts'

export const useWorkbenchStore = create<WorkbenchStoreState>((set, get) => {
  const persistence = createPersistence(set)
  const { schedulePersist, writePayload } = persistence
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
      persistence.cancelTimer()
      const nextLayout = createDefaultWorkbenchLayout()
      const nextCenter = createCenterNavigation()
      set({ layout: nextLayout, center: nextCenter, recovered: false })
      writePayload(serializeWorkbenchLayout(nextLayout))
    },

    retrySave() {
      persistence.retry(get().layout)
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
      persistence.activate()
    },

    resetWorkbench() {
      persistence.reset()
      set(initialState())
    },
  }
})
