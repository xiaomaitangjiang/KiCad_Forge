export {}
declare const self: SharedWorkerGlobalScope
const ports = new Map<MessagePort, number>()
const leaseMs = 90000
let source: EventSource | null = null
let connected = false
let sweep: number | undefined
let retry: number | undefined
let retryDelay = 1500

function emit(event: {type: string; id?: string; data?: unknown}) {
  for (const port of [...ports.keys()]) {
    try { port.postMessage(event) }
    catch { detach(port) }
  }
}

function resetConnection() {
  clearTimeout(retry)
  retry = undefined
  source?.close()
  source = null
  connected = false
  retryDelay = 1500
}

function detach(port: MessagePort) {
  ports.delete(port)
  port.close()
  if (ports.size === 0) {
    clearInterval(sweep)
    sweep = undefined
    resetConnection()
  }
}

function connect() {
  if (source || retry !== undefined || ports.size === 0) return
  if (typeof EventSource !== 'function') return
  const stream = new EventSource('/api/events')
  source = stream
  stream.onopen = () => {
    if (source !== stream) return
    retryDelay = 1500
    connected = true
    emit({ type: 'connected' })
  }
  stream.onerror = () => {
    if (source !== stream) return
    connected = false
    emit({ type: 'disconnected' })
    if (stream.readyState === EventSource.CLOSED) {
      source = null
      retry = setTimeout(() => {
        retry = undefined
        connect()
      }, retryDelay)
      retryDelay = Math.min(retryDelay * 2, 15000)
    }
  }
  for (const type of ['task.updated', 'import.progress', 'data.changed']) {
    stream.addEventListener(type, (event: MessageEvent<string>) => {
      if (source !== stream) return
      try { emit({ type, id: event.lastEventId, data: JSON.parse(event.data) }) }
      catch { /* Unreadable events are repaired by the next authoritative snapshot. */ }
    })
  }
}

self.onconnect = event => {
  const port = event.ports[0]
  port.onmessage = ({ data }) => {
    if (data?.type === 'detach') { detach(port); return }
    if (data?.type !== 'renew') return
    port.postMessage({ type: 'renewed' })
    if (!ports.has(port)) port.postMessage({ type: connected ? 'connected' : 'disconnected' })
    ports.set(port, Date.now())
    if (sweep === undefined) sweep = setInterval(() => {
      const expired = Date.now() - leaseMs
      for (const [client, seen] of [...ports]) {
        if (seen < expired) {
          try { client.postMessage({ type: 'expired' }) } catch { /* port may already be closed */ }
          detach(client)
        }
      }
    }, 15000)
    connect()
  }
}
