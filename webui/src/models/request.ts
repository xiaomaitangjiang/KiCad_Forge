import { createResourceModel } from './resource.ts'

type Reader<A extends unknown[], T> = (...args: A) => Promise<T>
type Validator<T> = (data: T) => boolean
interface Request<A extends unknown[], T> { read: Reader<A, T>; args: A; validate?: Validator<T> }

const key = 'request'

// One reusable resource per hook instance. React only subscribes and supplies
// the dependency-bound request function; results, errors and epochs live here.
export function createRequestModel<T, A extends unknown[] = []>() {
  const resources = createResourceModel<Request<A, T>, T>({
    load: ({ read, args }) => read(...args),
    validate: (data, { validate }) => {
      if (validate && !validate(data)) throw new Error('读取结果格式无效')
    },
    retainErrorWhileLoading: true,
  })
  const store = resources.get(key)
  let disposed = false
  let active = true

  function loadTracked(read: Reader<A, T>, args: A = [] as unknown as A, validate?: Validator<T>) {
    if (disposed || !active) return Promise.resolve({ status: 'superseded' as const })
    return resources.request(key, { read, args, validate })
  }
  async function load(...request: Parameters<typeof loadTracked>) {
    const outcome = await loadTracked(...request)
    return 'data' in outcome ? outcome.data : null
  }
  function setField<K extends 'data' | 'error'>(field: K, value: ReturnType<typeof store.getSnapshot>[K] | ((old: ReturnType<typeof store.getSnapshot>[K]) => ReturnType<typeof store.getSnapshot>[K])) {
    store.update(previous => {
      const next = typeof value === 'function'
        ? (value as (old: typeof previous[K]) => typeof previous[K])(previous[field]) : value
      return Object.is(next, previous[field]) ? previous : { ...previous, [field]: next }
    })
  }

  return {
    getSnapshot: store.getSnapshot,
    subscribe: store.subscribe,
    loadTracked,
    load,
    setData: (value: T | null | ((old: T | null) => T | null)) => setField('data', value),
    setError: (value: unknown) => setField('error', value),
    activate: () => { if (!disposed) active = true },
    invalidate: () => { active = false; if (!disposed) resources.invalidate(key) },
    dispose() { disposed = true; resources.disposeAll() },
  }
}
