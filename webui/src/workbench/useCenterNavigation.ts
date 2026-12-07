import { useCallback, useMemo, useReducer, useState } from 'react'
import { CENTER_HOME, MAX_CENTER_GROUPS, MAX_CENTER_GROUP_DEPTH, centerNavigationReducer,
  createCenterNavigation, leafDepth, pageViewId, viewPageKey, type Direction, type Sizes,
  type serializeCenterState } from './center-tree.ts'
export * from './center-tree.ts'

export function useCenterNavigation() {
  const [state, dispatch] = useReducer(centerNavigationReducer, undefined, createCenterNavigation)
  const [hydrated, setHydrated] = useState(false)
  const select = useCallback((key: string, groupId?: string) => dispatch({ type: 'select', key, groupId }), [])
  const selectView = useCallback((viewId: string, groupId?: string) => dispatch({ type: 'select', key: viewPageKey(viewId), groupId }), [])
  const ensureHomeOpen = useCallback(() => dispatch({ type: 'select', key: CENTER_HOME }), [])
  const close = useCallback((key: string, groupId?: string) => dispatch({ type: 'close', key, groupId }), [])
  const back = useCallback((groupId?: string) => dispatch({ type: 'back', groupId }), [])
  const prune = useCallback((viewIds: string[]) => dispatch({ type: 'prune', viewIds }), [])
  const selectInGroup = useCallback((groupId: string, key: string) => dispatch({ type: 'select', groupId, key }), [])
  const activateGroup = useCallback((groupId: string) => dispatch({ type: 'activate-group', groupId }), [])
  const splitGroup = useCallback((direction: Direction) => dispatch({ type: 'split', direction }), [])
  const movePage = useCallback((key: string, groupId: string) => dispatch({ type: 'move-page', key, groupId }), [])
  const moveNext = useCallback(() => dispatch({ type: 'move-next' }), [])
  const resizeGroup = useCallback((groupId: string, size: number) => dispatch({ type: 'resize-group', groupId, size }), [])
  const resizeGroups = useCallback((sizes: Sizes) => dispatch({ type: 'resize-groups', sizes }), [])
  const hydrate = useCallback((centerState: ReturnType<typeof serializeCenterState>) => {
    dispatch({ type: 'hydrate', state: centerState })
    setHydrated(true)
  }, [])
  const activeGroup = state.groups.find(group => group.id === state.activeGroupId) || state.groups[0]
  const viewId = pageViewId(activeGroup?.active)
  return useMemo(() => ({
    ...state,
    viewId,
    canBack: state.index > 0,
    groups: state.groups,
    tree: state.tree,
    activeGroupId: state.activeGroupId,
    activeGroup,
    groupCount: state.groups.length,
    canSplit: state.groups.length < MAX_CENTER_GROUPS
      && leafDepth(state.tree, state.activeGroupId) < MAX_CENTER_GROUP_DEPTH,
    canMoveNext: state.groups.length > 1 && Boolean(activeGroup?.active),
    hydrated,
    select,
    selectView,
    ensureHomeOpen,
    close,
    back,
    prune,
    selectInGroup,
    activateGroup,
    splitGroup,
    movePage,
    moveNext,
    resizeGroup,
    resizeGroups,
    hydrate,
  }), [state, activeGroup, viewId, hydrated, select, selectView, ensureHomeOpen, close, back, prune, selectInGroup,
    activateGroup, splitGroup, movePage, moveNext, resizeGroup, resizeGroups, hydrate])
}
