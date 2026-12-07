import type {
  FootprintGraphicDiffResult, GraphicsContract, GraphicView, ModelApi,
  SymbolGraphicDiffResult, TaskHandle, TasksContract,
} from '@kiforge/plugin-sdk'
import type { GitSnapshot } from './model.ts'
import { translate } from './i18n-text.ts'

export interface Comparison {
  repository_identity: string
  scope: 'worktree' | 'commit'
  oid: string | null
  diff_base: string | null
}
export interface GraphicFile {
  path: string
  old_path: string | null
  before_sha256: string | null
  after_sha256: string | null
}
export interface GraphicItem {
  id: string
  kind: 'symbol' | 'footprint'
  name: string
  library: string
  status: 'A' | 'D' | 'M' | 'R'
  file: GraphicFile
  inherited_from?: string
  summary?: { pins_changed?: number; graphics_changed?: boolean; properties_changed?: number } | null
}
interface ItemList {
  schema_version: string
  comparison: Comparison
  items: GraphicItem[]
  file_warnings: { path: string; error: string }[]
  truncated: boolean
}
interface Sources {
  comparison: Comparison
  item_id: string
  before_content: string | null
  after_content: string | null
}
type Graphic = SymbolGraphicDiffResult | FootprintGraphicDiffResult
type Phase = 'idle' | 'loading' | 'ready' | 'error' | 'cancelled'
type Resource<T> = { phase: Phase; data: T | null; error?: string; code?: string; cancelling?: boolean }
type ViewMode = 'compare' | 'overlay' | 'before' | 'after'
export interface CanvasState {
  mode: ViewMode
  zoom: number
  x: number
  y: number
  highlight: boolean
  beforeOpacity: number
  afterOpacity: number
  hidden: string[]
}
export const initialCanvas: CanvasState = {
  mode: 'compare', zoom: 1, x: 0, y: 0, highlight: true, beforeOpacity: 100, afterOpacity: 75, hidden: [],
}
type Context = { key: string; target_library: string; scope: Comparison['scope']; oid?: string; parent?: string }
type Channel = 'items' | 'source' | 'render' | 'patch'
interface GraphicSnapshot {
  worktreeMode: 'items' | 'text'
  historyMode: 'items' | 'files'
  filter: string
  search: string
  kind: 'all' | GraphicItem['kind']
  selected: GraphicItem | null
  items: Resource<ItemList>
  diff: Resource<Graphic>
  patch: Resource<{ patch: string; binary: boolean; truncated: boolean }>
  canvas: CanvasState
}
type Failure = Error & { code?: string }

const idle = <T,>(): Resource<T> => ({ phase: 'idle', data: null })
const loading = <T,>(): Resource<T> => ({ phase: 'loading', data: null })
const encode = new TextEncoder()
const mebibyte = 1024 * 1024

export function isGraphicPath(path: string) {
  return /\.(kicad_sym|kicad_mod)$/i.test(path)
}

function boundedCache<T>(maxSize: number, maxBytes: number) {
  const cache = new Map<string, { value: T; size: number }>()
  let bytes = 0
  return {
    get(key: string) {
      const hit = cache.get(key)
      if (!hit) return undefined
      cache.delete(key)
      cache.set(key, hit)
      return hit.value
    },
    set(key: string, value: T) {
      const size = encode.encode(JSON.stringify(value)).byteLength
      if (size > maxBytes) return
      bytes -= cache.get(key)?.size ?? 0
      cache.delete(key)
      cache.set(key, { value, size })
      bytes += size
      while (cache.size > maxSize || bytes > maxBytes) {
        const oldest = cache.keys().next().value!
        bytes -= cache.get(oldest)!.size
        cache.delete(oldest)
      }
    },
    clear() { cache.clear(); bytes = 0 },
  }
}

function fail(message: string, code?: string): Failure {
  return Object.assign(new Error(message), { code })
}

type Read = AbortController & { cancelTask?: () => void }

function taskResult<T>(tasks: TasksContract, action: string, args: Record<string, unknown>, operation: Read) {
  const { signal } = operation
  return new Promise<T>((resolve, reject) => {
    let handle: TaskHandle<T> | undefined
    let off: (() => void) | undefined
    let settled = false
    let cancelRequested = false
    const finish = () => {
      if (settled) return false
      settled = true
      signal.removeEventListener('abort', abort)
      delete operation.cancelTask
      off?.()
      return true
    }
    const abort = () => {
      if (!finish()) return
      void handle?.cancel().catch(() => {})
      reject(fail('', 'cancelled'))
    }
    if (signal.aborted) { abort(); return }
    operation.cancelTask = () => {
      if (cancelRequested) return
      cancelRequested = true
      void handle?.cancel().catch(error => { if (finish()) reject(error) })
    }
    signal.addEventListener('abort', abort, { once: true })
    void tasks.run<T>(action, args).then(value => {
      handle = value
      if (settled) { void handle.cancel().catch(() => {}); return }
      if (cancelRequested) void handle.cancel().catch(error => { if (finish()) reject(error) })
      const read = () => {
        const state = value.getSnapshot()
        if (!state.resultExpired && (state.state === 'queued' || state.state === 'running')) return
        if (!finish()) return
        const payload = state.result as { ok?: boolean; code?: string; error?: string } | undefined
        if (state.resultExpired)
          reject(fail(translate('读取结果已过期，请重试', 'Read result expired. Retry the request.'), 'result_expired'))
        else if (state.state === 'cancelled') reject(fail('', 'cancelled'))
        else if (state.state === 'succeeded' && payload?.ok === true) resolve(state.result as T)
        else reject(fail(payload?.error || state.error || translate('读取失败', 'Read failed'), payload?.code))
      }
      off = handle.subscribe(read)
      if (settled) off()
      else read()
    }).catch(error => { if (finish()) reject(error) })
  })
}

export function createGraphicModel(createStore: ModelApi['createStore'], tasks: TasksContract,
                                   graphics: GraphicsContract, main: () => GitSnapshot) {
  const store = createStore<GraphicSnapshot>({
    worktreeMode: 'items', historyMode: 'files', filter: '', search: '', kind: 'all',
    items: idle(), diff: idle(), patch: idle(), selected: null, canvas: initialCanvas,
  })
  const state = () => store.getSnapshot()
  const patch = (next: Partial<GraphicSnapshot>) => store.update(s => ({ ...s, ...next }))
  const reads = new Map<Channel, Read>()
  const commits = boundedCache<ItemList>(5, 4 * mebibyte)
  const cache = boundedCache<Sources | Graphic>(12, 8 * mebibyte)
  let context: Context | null = null
  let disposed = false
  let source: Sources | null = null
  let sourceKey = ''

  const stop = (channel: Channel) => {
    reads.get(channel)?.abort()
    reads.delete(channel)
  }
  const stopAll = () => { for (const channel of reads.keys()) stop(channel) }
  const begin = (channel: Channel) => {
    stop(channel)
    const read: Read = new AbortController()
    reads.set(channel, read)
    return read
  }
  const current = (channel: Channel, read: AbortController) =>
    !disposed && reads.get(channel) === read && !read.signal.aborted
  const settle = (channel: Channel, read: AbortController) => {
    if (!current(channel, read)) return false
    reads.delete(channel)
    return true
  }
  const rejected = (error: Failure): Resource<never> => ({
    phase: error.code === 'cancelled' ? 'cancelled' : 'error',
    data: null, error: error.message, code: error.code,
  })

  function nextContext(): Context | null {
    const view = main()
    if (!view.target || view.status.data?.initialized === false) return null
    if (view.tab === 'diff' && state().worktreeMode === 'items') {
      return { key: JSON.stringify(['worktree', view.target, view.status.data?.head_oid]),
        target_library: view.target, scope: 'worktree' }
    }
    const detail = view.detail.data
    if (view.tab === 'history' && state().historyMode === 'items' &&
        detail && detail.oid === view.selectedOid && detail.target === view.target &&
        detail.parentIndex === view.parentIndex) {
      return { key: JSON.stringify(['commit', view.target, detail.oid, detail.diffBase]),
        target_library: view.target, scope: 'commit', oid: detail.oid, parent: detail.diffBase ?? undefined }
    }
    return null
  }

  function clearSelection() {
    stop('source')
    stop('render')
    stop('patch')
    source = null
    sourceKey = ''
    patch({ selected: null, diff: idle(), patch: idle(), canvas: initialCanvas })
  }

  function sync(force = false) {
    if (disposed) return
    const next = nextContext()
    if (!force && next?.key === context?.key) return
    stopAll()
    source = null
    sourceKey = ''
    context = next
    patch({ items: idle(), selected: null, diff: idle(), patch: idle(), canvas: initialCanvas })
    if (!next) return
    const cached = !force && next.scope === 'commit' ? commits.get(next.key) : undefined
    if (cached) { patch({ items: { phase: 'ready', data: cached } }); return }
    const read = begin('items')
    patch({ items: loading() })
    const { key, ...args } = next
    void taskResult<ItemList>(tasks, 'changed_items', args, read).then(result => {
      if (!current('items', read)) return
      if (result.schema_version !== 'graphic_diff_v1' || !Array.isArray(result.items) ||
          !Array.isArray(result.file_warnings) || result.comparison?.scope !== next.scope ||
          (next.scope === 'commit' && (result.comparison.oid !== next.oid ||
            result.comparison.diff_base !== (next.parent ?? null))))
        throw fail(translate('变更列表格式无效', 'Invalid changed object listing'))
      if (!settle('items', read)) return
      if (next.scope === 'commit') commits.set(key, result)
      patch({ items: { phase: 'ready', data: result } })
    }).catch(error => {
      if (settle('items', read)) patch({ items: rejected(error) })
    })
  }

  function render(item: GraphicItem, view?: Partial<GraphicView>) {
    if (!source) return
    const data = source
    const key = JSON.stringify([sourceKey, view?.unit, view?.bodyStyle])
    stop('render')
    const cached = cache.get(key)
    if (cached && 'overlaySvg' in cached) {
      patch({ diff: { phase: 'ready', data: cached } })
      return
    }
    const read = begin('render')
    patch({ diff: { phase: 'loading', data: state().diff.data } })
    const footprint = (content: string | null) => content === null ? null : { mode: 'content' as const, content }
    const symbol = (content: string | null) => content === null ? null :
      { mode: 'content' as const, content, symbolName: item.name }
    const request = item.kind === 'symbol'
      ? graphics.diffSymbol({ before: symbol(data.before_content), after: symbol(data.after_content), ...view }, read.signal)
      : graphics.diffFootprint({ before: footprint(data.before_content), after: footprint(data.after_content) }, read.signal)
    void request.then(result => {
      if (!settle('render', read)) return
      cache.set(sourceKey, data)
      cache.set(key, result)
      patch({ diff: { phase: 'ready', data: result } })
    }).catch(error => { if (settle('render', read)) patch({ diff: rejected(error) }) })
  }

  function select(item: GraphicItem) {
    const list = state().items.data
    if (!context || !list || !list.items.includes(item)) return
    clearSelection()
    const selectionKey = JSON.stringify([context.key, list.comparison, item.id, item.file])
    patch({ selected: item, diff: loading() })
    const cached = context.scope === 'commit' ? cache.get(selectionKey) : undefined
    if (cached && 'before_content' in cached) {
      source = cached
      sourceKey = selectionKey
      render(item)
      return
    }
    const read = begin('source')
    void taskResult<Sources>(tasks, 'item_source', {
      target_library: context.target_library, comparison: list.comparison,
      id: item.id, kind: item.kind, name: item.name, status: item.status, file: item.file,
    }, read).then(result => {
      if (!current('source', read)) return
      if (result.item_id !== item.id ||
          JSON.stringify(result.comparison) !== JSON.stringify(list.comparison) ||
          [result.before_content, result.after_content].some(value => value !== null && typeof value !== 'string'))
        throw fail(translate('图形源码身份不一致', 'Graphic source identity mismatch'))
      if (!settle('source', read)) return
      source = result
      sourceKey = selectionKey
      cache.set(sourceKey, source)
      render(item)
    }).catch(error => { if (settle('source', read)) patch({ diff: rejected(error) }) })
  }

  function openPatch(file: GraphicFile) {
    const list = state().items.data
    if (!context || context.scope !== 'worktree' || !list) return
    const read = begin('patch')
    patch({ patch: loading() })
    void taskResult<{ patch: string; binary: boolean; truncated: boolean }>(tasks, 'diff', {
      target_library: context.target_library, format: 'file_patch_v1', comparison: list.comparison, file,
    }, read).then(result => {
      if (!current('patch', read)) return
      if (typeof result.patch !== 'string') throw fail(translate('文件差异格式无效', 'Invalid file patch'))
      if (settle('patch', read)) patch({ patch: { phase: 'ready', data: result } })
    }).catch(error => { if (settle('patch', read)) patch({ patch: rejected(error) }) })
  }

  function invalidate() {
    cache.clear()
    commits.clear()
    sync(true)
  }

  return {
    getSnapshot: state, subscribe: store.subscribe, sync, invalidate, select, openPatch,
    clearPatch: () => { stop('patch'); patch({ patch: idle() }) },
    setWorktreeMode: (mode: GraphicSnapshot['worktreeMode']) => {
      patch({ worktreeMode: mode, filter: '' }); sync()
    },
    setHistoryMode: (mode: GraphicSnapshot['historyMode']) => {
      patch({ historyMode: mode, filter: '' }); sync()
    },
    setFilter: (filter: string) => patch({ filter }),
    setSearch: (search: string) => patch({ search }),
    setKind: (kind: GraphicSnapshot['kind']) => patch({ kind }),
    setCanvas: (canvas: CanvasState) => patch({ canvas }),
    changeView: (view: Partial<GraphicView>) => {
      const selected = state().selected
      if (selected) render(selected, view)
    },
    resetRepository: () => {
      cache.clear()
      commits.clear()
      patch({ filter: '', search: '', kind: 'all' })
    },
    cancelItems: () => {
      const read = reads.get('items')
      if (read?.cancelTask) {
        patch({ items: { ...state().items, cancelling: true } })
        read.cancelTask()
      }
    },
    cancelSelection: () => {
      const read = reads.get('source')
      if (read?.cancelTask) {
        patch({ diff: { ...state().diff, cancelling: true } })
        read.cancelTask()
        return
      }
      stop('render')
      patch({ diff: { phase: 'cancelled', data: null } })
    },
    dispose() {
      disposed = true
      stopAll()
      commits.clear()
      cache.clear()
      source = null
      store.dispose()
    },
  }
}

export type GitGraphicModel = ReturnType<typeof createGraphicModel>
