export function getOverlayPortalContainer(): HTMLElement | undefined {
  if (typeof document === 'undefined') return undefined
  return document.getElementById('app-modal-root') ?? document.getElementById('root') ?? document.body
}
