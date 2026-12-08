// One plugin activation owns these cleanups until it is stopped or replaced.
export type Cleanup = () => void | Promise<void>
export type PluginScope = ReturnType<typeof createPluginScope>

export function createPluginScope({ onError = () => {} }: {onError?(cause: unknown): void} = {}) {
  const entries = new Set<Cleanup>()
  let pending: Promise<void> | null = null

  function run(disposer: Cleanup) {
    try {
      const result = disposer()
      if (result && result !== pending && typeof result.then === 'function') {
        return Promise.resolve(result).catch(onError)
      }
    } catch (error) {
      onError(error)
    }
  }

  function onDispose(disposer: Cleanup) {
    // Separate registrations of the same listener have independent lifetimes.
    const entry = () => disposer()
    entries.add(entry)
    return () => entries.delete(entry)
  }

  function add(disposer: Cleanup | void) {
    if (typeof disposer !== 'function') return () => {}
    if (pending) {
      run(disposer)
      return () => {}
    }
    const remove = onDispose(disposer)
    return () => { if (remove()) return run(disposer) }
  }

  return {
    get active() { return pending === null },
    add,
    onDispose(listener: Cleanup) {
      if (pending) return () => {}
      return onDispose(listener)
    },
    effect(setup: () => void | Cleanup) {
      return add(setup())
    },
    dispose() {
      if (pending) return pending
      let finish!: () => void
      pending = new Promise<void>(resolve => { finish = resolve })
      const tasks = []
      for (const entry of [...entries].reverse()) {
        if (!entries.delete(entry)) continue
        const task = run(entry)
        if (task) tasks.push(task)
      }
      Promise.allSettled(tasks).then(() => finish())
      return pending
    },
  }
}
