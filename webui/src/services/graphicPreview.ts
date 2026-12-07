export async function loadGraphicPreview(src: string, signal: AbortSignal, request = fetch): Promise<Blob> {
  for (let attempt = 0; ; attempt++) {
    signal.throwIfAborted()
    const response = await request(src, { signal })
    if (response.ok) return response.blob()
    const detail = await response.json().catch(() => null)
    if (attempt >= 3 || (response.status !== 429 && response.status !== 503))
      throw new Error(detail?.error || `HTTP ${response.status}`)
    await new Promise(resolve => setTimeout(resolve, 250 * 2 ** attempt))
  }
}
