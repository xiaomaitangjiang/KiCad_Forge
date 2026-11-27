const ports = new Map()
const leaseMs = 90000
let source = null
let connected = false
let sweep = null
let retry = null
let retryDelay = 1500

function emit(event) {
  for (const port of [...ports.keys()]) {
    try { port.postMessage(event) }
    catch { detach(port) }
  }
}

function resetConnection() {
  clearTimeout(retry)
  retry = null
  source?.close()
  source = null
  connected = false
  retryDelay = 1500
}

function detach(port) {
  ports.delete(port)
  port.close()
  if (ports.size === 0) {
    clearInterval(sweep)
    sweep = null
    resetConnection()
  }
}

function connect() {
  if (source || retry !== null || ports.size === 0) return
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
        retry = null
        connect()
      }, retryDelay)
      retryDelay = Math.min(retryDelay * 2, 15000)
    }
  }
  for (const type of ['task.updated', 'import.progress', 'data.changed']) {
    stream.addEventListener(type, event => {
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
    if (sweep === null) sweep = setInterval(() => {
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
