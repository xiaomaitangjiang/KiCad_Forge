import { useEffect, useRef } from 'react'
import { useOverlayDepth } from '../workbench/useOverlay.ts'

// 浮层（菜单/弹窗）存在时 Escape 归栈顶；没有浮层才清除待剪切标记（ED-005/044）。
export default function EscapeCutClearer({ active, onClear }: {active: boolean; onClear(): void}) {
  const depth = useOverlayDepth()
  const activeRef = useRef(active)
  const depthRef = useRef(depth)
  const onClearRef = useRef(onClear)
  activeRef.current = active
  depthRef.current = depth
  onClearRef.current = onClear
  useEffect(() => {
    const handler = (event: KeyboardEvent) => {
      if (event.key !== 'Escape' || event.defaultPrevented || event.isComposing || event.keyCode === 229) return
      if (depthRef.current > 0 || !activeRef.current) return
      onClearRef.current?.()
    }
    document.addEventListener('keydown', handler)
    return () => document.removeEventListener('keydown', handler)
  }, [])
  return null
}
