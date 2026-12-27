import { Toast } from '@base-ui/react/toast'

export const toastManager = Toast.createToastManager()
export function notify(message: string) {
  toastManager.close()
  toastManager.add({ title: message, timeout: 2800 })
}
export function clearToast() {
  toastManager.close()
}
