import { useEffect, useRef, useCallback } from 'react'
import { useTranslation } from 'react-i18next'
import { useOverlayLayer } from '../workbench/useOverlay.ts'

// ---- Generic Modal shell ----
// Dialog semantics + keyboard flow: Escape closes, focus moves into the
// dialog on open and returns to the trigger on close.
//
// onEscape（可选）只覆盖 Escape：嵌套弹窗里 Escape 应该先关最内层，
// 而 X / 遮罩仍走 onClose。默认行为与只有 onClose 时完全一致。
const FOCUSABLE = [
  'button:not([disabled])', '[href]', 'input:not([disabled]):not([type="hidden"])',
  'select:not([disabled])', 'textarea:not([disabled])', '[tabindex]:not([tabindex="-1"])',
].join(',')

/** @param {{title: import('react').ReactNode, children?: import('react').ReactNode, onClose?: () => void, onEscape?: () => void, className?: string}} props */
export function Modal({ title, children, onClose, onEscape, className = '' }: React.PropsWithChildren<{ title: string; onClose?: () => void; onEscape?: () => void; className?: string }>) {
  const { t } = useTranslation()
  const ref = useRef<HTMLDivElement>(null)
  // 关闭回调始终取「本次渲染」的那一个：Escape 监听只注册一次（effect []），
  // 若缓存首次的 onClose，嵌套弹窗里读到的旧闭包会绕过最新的冻结判断。
  const latest = useRef({ onClose, onEscape })
  latest.current = { onClose, onEscape }
  const requestClose = useCallback(() => { latest.current.onClose?.() }, [])
  const requestEscape = useCallback(() => { (latest.current.onEscape || latest.current.onClose)?.() }, [])
  // 有统一浮层栈时只让栈顶响应 Escape；单独挂 Modal 的测试保留 document 监听。
  const inOverlayStack = useOverlayLayer(requestEscape)
  useEffect(() => {
    const previous = document.activeElement
    const first = ref.current?.querySelector<HTMLElement>('[data-autofocus]')
      || ref.current?.querySelector<HTMLElement>('input, select, textarea, button')
    ;(first || ref.current)?.focus?.()
    return () => { if (previous instanceof HTMLElement) previous.focus() }
  }, [])
  useEffect(() => {
    if (inOverlayStack) return undefined
    const onKey = (e: KeyboardEvent) => { if (e.key === 'Escape') { e.stopPropagation(); requestEscape() } }
    document.addEventListener('keydown', onKey)
    return () => document.removeEventListener('keydown', onKey)
  }, [inOverlayStack, requestEscape])
  // 焦点循环只作用在弹窗内部；背景由遮罩阻断，不把页面其余控件卷进 Tab 顺序。
  const trapFocus = (event: React.KeyboardEvent) => {
    if (event.key !== 'Tab' || !ref.current) return
    const nodes = [...ref.current.querySelectorAll<HTMLElement>(FOCUSABLE)]
      .filter(node => node.getClientRects().length > 0)
    if (!nodes.length) { event.preventDefault(); ref.current.focus(); return }
    const first = nodes[0]
    const last = nodes[nodes.length - 1]
    const active = document.activeElement
    if (event.shiftKey && (active === first || !ref.current.contains(active))) {
      event.preventDefault(); last.focus()
    } else if (!event.shiftKey && (active === last || !ref.current.contains(active))) {
      event.preventDefault(); first.focus()
    }
  }
  return (
    <div className="modal-overlay show" onClick={e => { if (e.target === e.currentTarget) requestClose() }}>
      <div className={`modal ${className}`.trim()} ref={ref} role="dialog" aria-modal="true"
        aria-label={title} tabIndex={-1} onKeyDown={trapFocus}>
        <div className="modal-header">
          <h3>{title}</h3>
          <button className="modal-close" aria-label={t('inspector.close')} onClick={requestClose}>
            <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2"><line x1="18" y1="6" x2="6" y2="18"/><line x1="6" y1="6" x2="18" y2="18"/></svg>
          </button>
        </div>
        {children}
      </div>
    </div>
  )
}

// ---- Confirm Dialog ----
// 短确认也走统一 Modal：Escape 只关最上层、焦点进入确认按钮并在关闭后回到触发点。
export function ConfirmDialog({
  title, message, confirmLabel, cancelLabel, danger = false, onConfirm, onCancel,
}: { title: string; message: React.ReactNode; cancelLabel: string; confirmLabel: string; danger?: boolean; onCancel(): void; onConfirm(): void }) {
  return (
    <Modal title={title} className="confirm-modal" onClose={onCancel}>
      <p className="confirm-message">{message}</p>
      <div className="btn-row confirm-actions">
        <button type="button" className="btn-ghost" data-autofocus onClick={onCancel}>{cancelLabel}</button>
        <button type="button" className={`btn-primary${danger ? ' confirm-danger' : ''}`}
          onClick={onConfirm}>{confirmLabel}</button>
      </div>
    </Modal>
  )
}
