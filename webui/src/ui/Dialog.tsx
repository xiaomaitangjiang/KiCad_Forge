import { useCallback, useRef } from 'react'
import { Dialog } from '@base-ui/react/dialog'
import { AlertDialog } from '@base-ui/react/alert-dialog'
import { useTranslation } from 'react-i18next'
import { getOverlayPortalContainer } from './portal.ts'

interface ModalProps {
  title: string
  onClose?: () => void
  onEscape?: () => void
  className?: string
}

export function Modal({ title, children, onClose, onEscape, className = '' }: React.PropsWithChildren<ModalProps>) {
  const { t } = useTranslation()
  const popupRef = useRef<HTMLDivElement>(null)
  const latest = useRef({ onClose, onEscape })
  latest.current = { onClose, onEscape }

  const handleOpenChange = useCallback((open: boolean, details: Dialog.Root.ChangeEventDetails) => {
    if (open) return
    if (details.reason === 'escape-key') {
      ;(latest.current.onEscape || latest.current.onClose)?.()
    } else {
      latest.current.onClose?.()
    }
  }, [])

  const resolveInitialFocus = useCallback(() => {
    const target = popupRef.current?.querySelector<HTMLElement>('[data-autofocus]')
    return target ?? true
  }, [])

  return (
    <Dialog.Root open modal onOpenChange={handleOpenChange}>
      <Dialog.Portal container={getOverlayPortalContainer()}>
        <Dialog.Viewport className="modal-overlay show">
          <Dialog.Popup
            ref={popupRef}
            className={`modal ${className}`.trim()}
            aria-label={title}
            initialFocus={resolveInitialFocus}
          >
            <div className="modal-header">
              <Dialog.Title render={<h3 />}>{title}</Dialog.Title>
              <Dialog.Close
                type="button"
                className="modal-close"
                aria-label={t('inspector.close')}
              >
                <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2">
                  <line x1="18" y1="6" x2="6" y2="18" />
                  <line x1="6" y1="6" x2="18" y2="18" />
                </svg>
              </Dialog.Close>
            </div>
            {children}
          </Dialog.Popup>
        </Dialog.Viewport>
      </Dialog.Portal>
    </Dialog.Root>
  )
}

interface ConfirmDialogProps {
  title: string
  message: React.ReactNode
  cancelLabel: string
  confirmLabel: string
  danger?: boolean
  onCancel(): void
  onConfirm(): void
}

export function ConfirmDialog({
  title,
  message,
  confirmLabel,
  cancelLabel,
  danger = false,
  onConfirm,
  onCancel,
}: ConfirmDialogProps) {
  const { t } = useTranslation()
  const popupRef = useRef<HTMLDivElement>(null)
  const latest = useRef({ onCancel })
  latest.current = { onCancel }

  const handleOpenChange = useCallback((open: boolean) => {
    if (!open) latest.current.onCancel()
  }, [])

  const resolveInitialFocus = useCallback(() => {
    const target = popupRef.current?.querySelector<HTMLElement>('[data-autofocus]')
    return target ?? true
  }, [])

  return (
    <AlertDialog.Root open onOpenChange={handleOpenChange}>
      <AlertDialog.Portal container={getOverlayPortalContainer()}>
        <AlertDialog.Viewport
          className="modal-overlay show"
          onClick={(event) => {
            if (event.target === event.currentTarget) onCancel()
          }}
        >
          <AlertDialog.Popup
            ref={popupRef}
            className="modal confirm-modal"
            aria-label={title}
            initialFocus={resolveInitialFocus}
          >
            <div className="modal-header">
              <AlertDialog.Title render={<h3 />}>{title}</AlertDialog.Title>
              <AlertDialog.Close
                type="button"
                className="modal-close"
                aria-label={t('inspector.close')}
              >
                <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2">
                  <line x1="18" y1="6" x2="6" y2="18" />
                  <line x1="6" y1="6" x2="18" y2="18" />
                </svg>
              </AlertDialog.Close>
            </div>
            <AlertDialog.Description render={<p className="confirm-message" />}>
              {message}
            </AlertDialog.Description>
            <div className="btn-row confirm-actions">
              <button type="button" className="btn-ghost" data-autofocus onClick={onCancel}>
                {cancelLabel}
              </button>
              <button
                type="button"
                className={`btn-primary${danger ? ' confirm-danger' : ''}`}
                onClick={onConfirm}
              >
                {confirmLabel}
              </button>
            </div>
          </AlertDialog.Popup>
        </AlertDialog.Viewport>
      </AlertDialog.Portal>
    </AlertDialog.Root>
  )
}

interface DrawerDialogProps {
  open: boolean
  title: string
  closeLabel: string
  width: number
  onClose(): void
}

export function DrawerDialog({
  open,
  title,
  closeLabel,
  width,
  onClose,
  children,
}: React.PropsWithChildren<DrawerDialogProps>) {
  if (!open) return null
  return (
    <Dialog.Root
      open={open}
      modal
      onOpenChange={(nextOpen) => {
        if (!nextOpen) onClose()
      }}
    >
      <Dialog.Portal container={getOverlayPortalContainer()}>
        <Dialog.Viewport className="workbench-overlay">
          <Dialog.Backdrop
            render={<button type="button" aria-label={closeLabel} />}
            className="workbench-overlay-backdrop"
          />
          <Dialog.Popup
            className="workbench-overlay-panel"
            aria-label={title}
            style={{ width }}
          >
            <Dialog.Close
              type="button"
              className="workbench-overlay-close"
              aria-label={closeLabel}
            >
              ×
            </Dialog.Close>
            {children}
          </Dialog.Popup>
        </Dialog.Viewport>
      </Dialog.Portal>
    </Dialog.Root>
  )
}
