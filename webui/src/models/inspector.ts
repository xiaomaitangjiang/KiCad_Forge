import { createSnapshotStore } from '@kiforge/plugin-sdk'
import { createResourceModel } from './resource.ts'
import type { ResourceSnapshot } from './resource.ts'
import type { SymbolRow } from './symbol-response.ts'
import type { Binding, Candidate, Match } from './binding-response.ts'
import type { inspectorService } from '../services/inspector.ts'
import { footprintView } from '../lib/footprintStatus.ts'

type Picker = 'footprint' | 'model'
type Key = 'binding' | 'search' | 'matches'
type ReadState<T> = Pick<ResourceSnapshot<T>, 'status' | 'data' | 'error'>
interface InspectorState {
  selected: SymbolRow | null
  picker: Picker | null
  query: string
  busy: boolean
  matchesOpen: boolean
  binding: ReadState<Binding>
  search: ReadState<Candidate[]>
  matches: ReadState<Match[]>
}
type DetailRead = (options: { signal: AbortSignal }) => Promise<Binding | Candidate[] | Match[]>
const idle = () => ({ status: 'idle' as const, data: null, error: null })
const initial = (): InspectorState => ({
  selected: null, picker: null, query: '', busy: false, matchesOpen: false,
  binding: idle(), search: idle(), matches: idle(),
})

// Only the current selection owns resources. Query snapshots are referenced by
// the public snapshot; React does not keep a second set of query state/epochs.
export function createInspectorModel({ service, refresh = async () => {} }: { service: typeof inspectorService; refresh?: () => unknown }) {
  const store = createSnapshotStore(initial())
  const resources = createResourceModel({
    load: (run: DetailRead, options) => run(options),
    validate(data) {
      if (!data || typeof data !== 'object') throw new TypeError('Invalid inspector response')
    },
  })
  const subscriptions = new Map<Key, () => void>()
  let session = 0
  let interaction = 0
  let submission: { session: number; interaction: number } | null = null
  let disposed = false

  function patch(value: Partial<InspectorState>) { store.update(previous => ({ ...previous, ...value })) }
  function release(key: Key) {
    subscriptions.get(key)?.()
    subscriptions.delete(key)
    resources.dispose(key)
  }
  function read(key: Key, load: DetailRead) {
    if (!subscriptions.has(key)) {
      const resource = resources.get(key)
      subscriptions.set(key, resource.subscribe(() => patch({ [key]: resource.getSnapshot() })))
    }
    return resources.request(key, load)
  }
  function clearResources() {
    for (const off of subscriptions.values()) off()
    subscriptions.clear()
    resources.disposeAll()
  }
  function select(selected: SymbolRow | null) {
    if (disposed) return Promise.resolve({ status: 'superseded' })
    session++
    interaction++
    submission = null
    clearResources()
    store.set({ ...initial(), selected })
    return selected ? reloadBinding() : Promise.resolve({ status: 'published' })
  }
  function reloadBinding() {
    const selected = store.getSnapshot().selected
    return selected ? read('binding', options => service.getBinding(selected.id, options)) : Promise.resolve({ status: 'superseded' })
  }
  function resetPicker() {
    release('search')
    patch({ picker: null, query: '', search: idle() })
  }
  function closePicker() { interaction++; resetPicker() }
  function openPicker(kind: Picker) {
    if (!store.getSnapshot().selected || disposed) return Promise.resolve({ status: 'superseded' })
    interaction++
    release('search')
    patch({ picker: kind, query: '', search: idle() })
    return search('')
  }
  function search(query: string) {
    const { selected, picker, binding } = store.getSnapshot()
    if (!selected || !picker || disposed) return Promise.resolve({ status: 'superseded' })
    patch({ query })
    const near = picker === 'footprint'
      ? binding.data?.footprint_name || selected.footprint || ''
      : binding.data?.model_name || ''
    return read('search', options => picker === 'footprint' ? service.searchFootprints(query, near, options) : service.searchModels(query, near, options))
  }
  function closeMatches() {
    release('matches')
    patch({ matchesOpen: false, matches: idle() })
  }
  function findMatches() {
    const selected = store.getSnapshot().selected
    if (!selected || disposed) return Promise.resolve({ status: 'superseded' })
    patch({ matchesOpen: true })
    return read('matches', options => service.getMatches(selected.id, options))
  }
  async function refreshCurrent() {
    const ownSession = session
    const [binding, refreshed] = await Promise.all([
      reloadBinding(),
      Promise.resolve().then(refresh).then(() => null, error => error),
    ])
    if (ownSession !== session || disposed) return { status: 'superseded' }
    const error = refreshed || ('error' in binding && binding.status === 'failed' ? binding.error : null)
    return error ? { status: 'refresh-failed', error } : { status: 'published' }
  }
  async function write(kind: Picker | null, item: Binding, id: string, fromMatches = false) {
    const current = store.getSnapshot()
    if (!current.selected || disposed) return { status: 'superseded' }
    if (kind === 'footprint' && !fromMatches && !footprintView(item).available) return { status: 'unavailable' }
    if (submission) return { status: 'busy' }
    const request = { session, interaction }
    submission = request
    patch({ busy: true })
    const isCurrent = () => submission === request && session === request.session && interaction === request.interaction && !disposed
    try {
      let result
      if (kind === 'footprint') {
        result = await service.bindFootprint(current.selected.id, id)
      } else {
        const binding = current.binding.data || await service.getBinding(current.selected.id)
        if (!isCurrent()) return { status: 'superseded' }
        if (!binding?.footprint_id) return { status: 'missing-footprint' }
        result = await service.bindModel(binding.footprint_id, id)
      }
      if (!isCurrent()) return { status: 'superseded' }
      if (!result?.ok) return { status: 'failed', error: new Error(result?.error || '') }
      if (fromMatches) closeMatches()
      else resetPicker()
      return await refreshCurrent()
    } catch (error) {
      return isCurrent() ? { status: 'failed', error } : { status: 'superseded' }
    } finally {
      if (submission === request) {
        submission = null
        patch({ busy: false })
      }
    }
  }
  function dispose() {
    if (disposed) return
    select(null)
    disposed = true
    store.dispose()
  }
  return {
    getSnapshot: store.getSnapshot, subscribe: store.subscribe,
    select, openPicker, closePicker, search, findMatches, closeMatches,
    selectCandidate: (item: Candidate) => write(store.getSnapshot().picker, item, item.id),
    pickMatch: (item: Match) => write('footprint', item, item.footprint_id, true),
    refresh: refreshCurrent, dispose,
  }
}
