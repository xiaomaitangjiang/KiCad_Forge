import { Toast } from '@base-ui/react/toast'
import { toastManager } from '../lib/notifications.ts'

function ToastBridge() {
  const { toasts } = Toast.useToastManager()
  const active = toasts.find(item => !item.limited && item.transitionStatus !== 'ending')

  return (
    <Toast.Viewport
      id="toast"
      className={active ? 'show' : ''}
      role="status"
      aria-live="polite"
    >
      {toasts.map(item => (
        <Toast.Root key={item.id} toast={item} hidden={item !== active}>
          {item === active && <Toast.Title>{item.title}</Toast.Title>}
        </Toast.Root>
      ))}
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
