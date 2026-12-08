import { useState, useEffect } from 'react'

export function useNativeWindow() {
  const [nativeWindow, setNativeWindow] = useState(false)
  const [maximized, setMaximized] = useState(false)
  // The native binding is injected before page load; retry briefly in case the
  // first React render lands before WebView2 exposes it.
  useEffect(() => {
    let attempts = 0
    let timer: ReturnType<typeof setTimeout> | undefined
    const check = () => {
      if (typeof window.kforge_window === 'function') setNativeWindow(true)
      else if (attempts++ < 20) timer = setTimeout(check, 100)
    }
    check()
    return () => { if (timer) clearTimeout(timer) }
  }, [])

  useEffect(() => {
    if (!nativeWindow) return undefined
    let alive = true
    const sync = () => {
      try {
        window.kforge_window?.('state')
          .then((result) => {
            if (alive && typeof result?.maximized === 'boolean') setMaximized(result.maximized)
          })
          .catch(() => {})
      } catch { /* binding unavailable */ }
    }
    sync()
    window.addEventListener('resize', sync)
    return () => {
      alive = false
      window.removeEventListener('resize', sync)
    }
  }, [nativeWindow])

  async function windowAction(action: string) {
    if (!nativeWindow) return
    try {
      const result = await window.kforge_window?.(action)
      if (typeof result?.maximized === 'boolean') setMaximized(result.maximized)
    } catch { /* window is closing or the binding is unavailable */ }
  }

  function onTopbarPointerDown(event: React.PointerEvent) {
    if (!nativeWindow || event.button !== 0) return
    if (event.target instanceof Element && event.target.closest('button, input, a, .topbar-menu, .topbar-controls')) return
    window.kforge_window?.('drag').catch(() => {})
  }
  return { nativeWindow, maximized, windowAction, onTopbarPointerDown }
}
