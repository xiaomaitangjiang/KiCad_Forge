import { useRef, useEffect } from 'react'
import { createOverlayStore, OverlayContext } from './useOverlay.ts'

export function OverlayProvider({ children }: React.PropsWithChildren) {
  const storeRef = useRef<ReturnType<typeof createOverlayStore> | null>(null)
  if (!storeRef.current) storeRef.current = createOverlayStore()

  useEffect(() => {
    const onKeyDown = (event: KeyboardEvent) => {
      if (event.key !== 'Escape' || event.defaultPrevented) return
      const layer = storeRef.current?.top()
      if (!layer) return
      event.preventDefault()
      event.stopPropagation()
      layer.handler()
    }
    document.addEventListener('keydown', onKeyDown)
    return () => document.removeEventListener('keydown', onKeyDown)
  }, [])

  return <OverlayContext.Provider value={storeRef.current}>{children}</OverlayContext.Provider>
}
