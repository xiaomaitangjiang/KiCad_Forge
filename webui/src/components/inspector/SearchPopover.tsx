import type { Candidate } from '../../models/binding-response.ts'
import { useCallback, useEffect, useLayoutEffect, useRef, useState } from 'react'
import { createPortal } from 'react-dom'
import { useTranslation } from 'react-i18next'
import { footprintView } from '../../lib/footprintStatus.ts'
import { useOverlayLayer } from '../../workbench/useOverlay.ts'
import Icon from '../../ui/Icon.tsx'

type Picker = 'footprint' | 'model'
interface PopoverProps {
  open: boolean
  anchorEl: HTMLElement | null
  query: string
  results: Candidate[]
  kind: Picker | null
  error: string
  placeholder: string
  onQuery(value: string): void
  onSelect(item: Candidate): void
  onClose(): void
}
export default function SearchPopover({ open, anchorEl, query, results, kind, error, placeholder, onQuery, onSelect, onClose }: PopoverProps) {
  const { t } = useTranslation()
  const popRef = useRef<HTMLDivElement>(null)
  const inputRef = useRef<HTMLInputElement>(null)
  const focusedRef = useRef(false)
  const [pos, setPos] = useState<{ top: number; left: number; width: number; maxHeight: number } | null>(null)
  // 搜索浮层进同一浮层栈：Escape 只关它；关闭后焦点回到打开它的字段。
  const popInStack = useOverlayLayer(onClose, open)
  useEffect(() => {
    if (!open || popInStack) return undefined
    const onKey = (event: KeyboardEvent) => {
      if (event.key !== 'Escape') return
      event.stopPropagation()
      onClose()
    }
    document.addEventListener('keydown', onKey)
    return () => document.removeEventListener('keydown', onKey)
  }, [open, popInStack, onClose])
  useEffect(() => {
    if (!open) return undefined
    return () => { if (anchorEl?.isConnected) anchorEl.focus?.() }
  }, [open, anchorEl])
  // 首次定位前浮层是 visibility:hidden，autoFocus 在那个阶段拿不到焦点；可见后再聚焦一次。
  useEffect(() => {
    if (!open) { focusedRef.current = false; return }
    if (!pos || focusedRef.current) return
    focusedRef.current = true
    inputRef.current?.focus()
  }, [open, pos])

  const place = useCallback(() => {
    if (!open || !anchorEl) return
    const a = anchorEl.getBoundingClientRect()
    const width = Math.min(360, window.innerWidth - 24)
    // Measure real height (capped) from the DOM if mounted, else estimate
    const h = popRef.current ? popRef.current.offsetHeight : 200
    const above = a.top - 8
    let top, maxH
    if (above >= Math.min(240, h)) {           // enough room above
      top = a.top - h - 8; maxH = a.top - 16
    } else {                                    // pop below
      top = a.bottom + 8; maxH = window.innerHeight - a.bottom - 24
    }
    let left = Math.min(a.left, window.innerWidth - width - 16)
    left = Math.max(8, left)
    setPos({ top, left, width, maxHeight: Math.max(160, Math.min(320, maxH)) })
  }, [open, anchorEl])

  // Re-measure only when the popover's inputs change. Without a dependency
  // array this ran on EVERY render, and place() always setPos()s a fresh
  // object literal → render → effect → setPos → render → … infinite loop
  // (browser freeze / white screen).
  useLayoutEffect(() => { place() }, [place, query, results, error])
  useEffect(() => {
    if (!open || !anchorEl) return
    window.addEventListener('resize', place)
    return () => window.removeEventListener('resize', place)
  }, [open, anchorEl, place])

  if (!open) return null
  return createPortal(
    <div className="search-popover" ref={popRef}
      style={pos ? { top: pos.top, left: pos.left, width: pos.width, maxHeight: pos.maxHeight } : { visibility: 'hidden' }}>
      <div className="search-popover-header">
        <input ref={inputRef} autoFocus value={query} onChange={e => onQuery(e.target.value)}
          placeholder={placeholder} className="search-popover-input" />
        <button type="button" className="search-popover-close"
          aria-label={t('inspector.close')} title={t('inspector.close')}
          onClick={onClose}>
          <Icon name="close" size={13} />
        </button>
      </div>
      <div className="search-popover-list">
        {/* 搜索失败要显示真实错误，不能伪装成「没有候选」 */}
        {error && <div className="search-popover-error" data-testid="search-popover-error">{error}</div>}
        {!error && results.length === 0 && <div className="search-popover-empty">{query.length > 0 ? '—' : '...'}</div>}
        {results.map(r => {
          // 封装候选只在服务端说 available 时可选；缺少状态=未检查，也不是可用
          const state = kind === 'footprint' ? footprintView(r) : null
          const selectable = state === null || state.available
          return (
            <div key={r.id}
              className={`search-popover-item${selectable ? '' : ' disabled'}`}
              data-status={state ? state.status : undefined}
              data-selectable={state ? (selectable ? 'true' : 'false') : undefined}
              onClick={() => selectable && onSelect(r)}>
              <span className="search-popover-name">{r.name}</span>
              {r.pad_count != null && <span className="search-popover-extra">{r.pad_count}p</span>}
              {r.format != null && <span className="search-popover-extra">{r.format}</span>}
              {state && !state.available && (
                <span className={`status-note ${state.tone}`}>
                  {t(state.labelKey)}{state.reasonKey ? `（${t(state.reasonKey)}）` : ''}
                </span>
              )}
            </div>
          )
        })}
      </div>
    </div>,
    document.body)
}
