import { useEffect } from 'react'
import { Toast } from '@base-ui/react/toast'
import { useDialogStore } from '../stores/dialogStore.ts'

const toastManager = Toast.createToastManager()

function ToastBridge() {
  const toast = useDialogStore((s) => s.toast)

  useEffect(() => {
    if (!toast) return
    const id = toastManager.add({ title: toast, timeout: 2800 })
    return () => { toastManager.close(id) }
  }, [toast])

  return (
    <Toast.Viewport
      id="toast"
      className={toast ? 'show' : ''}
      role="status"
      aria-live="polite"
    >
      {toast}
    </Toast.Viewport>
  )
}

export default function ToastHost() {
  return (
    <Toast.Provider toastManager={toastManager} timeout={2800} limit={1}>
      <ToastBridge />
    </Toast.Provider>
  )
}
