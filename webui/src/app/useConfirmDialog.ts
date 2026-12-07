import { useCallback, useRef, useState } from 'react'

export function useConfirmDialog() {
  // 确认弹窗（替代 window.confirm）：复用统一 Modal，进入浮层栈并做焦点恢复。
  const [confirmState, setConfirmState] = useState({
    open: false, message: '', title: '', confirmLabel: '', danger: true,
  })
  const confirmResolve = useRef<((answer: boolean) => void) | null>(null)

  const showConfirm = useCallback((message: string, options: {title?: string; confirmLabel?: string; danger?: boolean} = {}) => {
    return new Promise<boolean>((resolve) => {
      confirmResolve.current = resolve
      setConfirmState({
        open: true,
        message,
        title: options.title || '',
        confirmLabel: options.confirmLabel || '',
        danger: options.danger !== false,
      })
    })
  }, [])

  const handleConfirmYes = useCallback(() => {
    confirmResolve.current?.(true)
    confirmResolve.current = null
    setConfirmState({ open: false, message: '', title: '', confirmLabel: '', danger: true })
  }, [])

  const handleConfirmNo = useCallback(() => {
    confirmResolve.current?.(false)
    confirmResolve.current = null
    setConfirmState({ open: false, message: '', title: '', confirmLabel: '', danger: true })
  }, [])

  return { confirmState, showConfirm, handleConfirmYes, handleConfirmNo }
}
