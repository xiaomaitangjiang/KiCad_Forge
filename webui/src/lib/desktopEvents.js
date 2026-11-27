export function createDesktopEvents({
  createWorker = () => new SharedWorker(new URL('./desktopEvents.worker.js', import.meta.url),
    { name: 'kiforge-events', type: 'module' }),
  renewIntervalMs = 15000,
  leaseTimeoutMs = 90000,
  now = Date.now,
} = {}) {
  const listeners = new Set()
  let connected = false

  function dispatch(event) {
    if (!event || typeof event.type !== 'string') return
    if (event.type === 'connected' || event.type === 'disconnected') {
      const next = event.type === 'connected'
      if (connected === next) return
      connected = next
    }
    for (const listener of listeners) listener(event)
  }

  function start() {
    let port = null
    let worker = null
    let renew = null
    let lastAck = 0
    const detach = () => {
      clearInterval(renew)
      renew = null
      if (port) {
        try { port.postMessage({ type: 'detach' }) } catch { /* port may already be closed */ }
        try { port.close() } catch { /* ignore */ }
      }
      port = null
      worker = null
      dispatch({ type: 'disconnected' })
    }
    const attach = () => {
      if (worker) return
      try {
        const current = createWorker()
        worker = current
        port = current.port
        current.onerror = () => { if (worker === current) detach() }
        port.onmessageerror = detach
        lastAck = now()
        port.onmessage = event => {
          if (event.data?.type === 'renewed') lastAck = now()
          else if (event.data?.type === 'expired') { detach(); attach() }
          else dispatch(event.data)
        }
        const ping = () => {
          if (now() - lastAck > leaseTimeoutMs) { detach(); attach(); return }
          try { port?.postMessage({ type: 'renew' }) }
          catch { detach() }
        }
        ping()
        renew = setInterval(ping, renewIntervalMs)
      } catch {
        // The regular task/import readers stay available during fallback.
        detach()
      }
    }
    attach()
    const onWake = () => {
      if (!worker || now() - lastAck > leaseTimeoutMs) {
        detach()
        attach()
      } else {
        try { port?.postMessage({ type: 'renew' }) }
        catch { detach() }
      }
    }
    const onVisible = () => {
      if (globalThis.document?.visibilityState === 'visible') onWake()
    }
    globalThis.addEventListener?.('pagehide', detach)
    globalThis.addEventListener?.('pageshow', attach)
    globalThis.document?.addEventListener('visibilitychange', onVisible)
    globalThis.document?.addEventListener('resume', onWake)
    return () => {
      globalThis.removeEventListener?.('pagehide', detach)
      globalThis.removeEventListener?.('pageshow', attach)
      globalThis.document?.removeEventListener('visibilitychange', onVisible)
      globalThis.document?.removeEventListener('resume', onWake)
      detach()
    }
  }

  return {
    start,
    isConnected: () => connected,
    subscribe(listener) {
      listeners.add(listener)
      return () => listeners.delete(listener)
    },
  }
}

export const desktopEvents = createDesktopEvents()

export function watchDesktopData({
  events = desktopEvents,
  readStatus,
  syncData,
  refreshLibraries,
  canRead = () => true,
  retries = [250, 500, 1000, 2000, 4000, 8000],
  debounceMs = 100,
}) {
  let generation = 0
  let timer = null
  let controller = null
  let pending

  function stop() {
    generation += 1
    clearTimeout(timer)
    controller?.abort()
  }

  function refresh(version) {
    if (version && pending?.instance_id === version.instance_id
        && pending.data_revision > version.data_revision) version = pending
    pending = version
    stop()
    if (!canRead()) return
    const current = generation
    controller = new AbortController()
    const { signal } = controller
    let synced = false
    async function run(attempt) {
      if (!canRead()) return
      let result
      try {
        result = await readStatus(signal)
      } catch {
        result = { status: 'failed' }
      }
      if (current !== generation) return
      const latest = result?.version ?? version
      if (latest && !synced) {
        synced = syncData(latest)
        if (synced) void refreshLibraries?.()
      } else if (result?.status === 'published' && !latest) synced = true
      if (synced && result?.status === 'published') pending = undefined
      if (attempt < retries.length && (!synced || result?.status === 'failed')) {
        timer = setTimeout(() => void run(attempt + 1), retries[attempt])
      }
    }
    timer = setTimeout(() => void run(0), debounceMs)
  }

  const unsubscribe = events.subscribe(event => {
    if (event.type === 'disconnected') stop()
    if (event.type === 'connected') refresh(null)
    if (event.type === 'data.changed') refresh(event.data)
  })
  if (events.isConnected()) refresh(null)
  const dispose = () => { unsubscribe(); stop() }
  dispose.pause = stop
  dispose.resume = (confirmed = null) => {
    if (pending === undefined) return
    if (confirmed && pending?.instance_id === confirmed.instance_id
        && pending.data_revision <= confirmed.data_revision) {
      pending = undefined
      return
    }
    refresh(pending)
  }
  return dispose
}
