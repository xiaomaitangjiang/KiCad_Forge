import { useEffect } from 'react'

function hasVisibleOverlay(): boolean {
  if (typeof document === 'undefined') return false
  const nodes = document.querySelectorAll('[role="dialog"], [role="alertdialog"], [role="menu"]')
  for (const node of nodes) {
    if (node.getClientRects().length > 0) return true
  }
  return false
}

// 浮层（菜单/弹窗）存在时 Escape 归栈顶；没有浮层才清除待剪切标记（ED-005/044）。
export default function EscapeCutClearer({ active, onClear }: {active: boolean; onClear(): void}) {
  useEffect(() => {
    const handler = (event: KeyboardEvent) => {
      if (event.key !== 'Escape' || event.defaultPrevented || event.isComposing || event.keyCode === 229) return
      if (!active || hasVisibleOverlay()) return
      onClear()
    }
    document.addEventListener('keydown', handler)
    return () => document.removeEventListener('keydown', handler)
  }, [active, onClear])
  return null
}
