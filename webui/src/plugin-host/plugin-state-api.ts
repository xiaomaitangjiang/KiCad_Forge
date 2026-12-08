// Host plugin enable/disable state. The backend owns admission + revision; the
// frontend loader mirrors it. Calls are best-effort for pages without the API
// (e.g. the prototype mock server).
function encode(value: string) {
  return encodeURIComponent(String(value))
}

export function createPluginStateApi(fetchImpl = globalThis.fetch) {
  async function request(path: string, options: RequestInit = {}): Promise<{revision: number; enabled: boolean}> {
    const response = await fetchImpl(path, {
      cache: 'no-store',
      ...options,
      headers: { 'content-type': 'application/json', ...(options.headers ?? {}) },
    })
    let body = null
    try {
      body = await response.json()
    } catch {
      body = null
    }
    if (!response.ok) {
      const error = new Error(body?.error || `plugin state request failed: HTTP ${response.status}`)
      Object.assign(error, {status: response.status, code: body?.error, body})
      throw error
    }
    return body
  }

  return {
    get(pluginId: string) {
      return request(`/api/plugins/${encode(pluginId)}/state`)
    },
    set(pluginId: string, enabled: boolean, ifRevision?: number) {
      return request(`/api/plugins/${encode(pluginId)}/state`, {
        method: 'POST',
        body: JSON.stringify({
          enabled,
          ...(ifRevision != null ? { if_revision: ifRevision } : {}),
        }),
      })
    },
  }
}
