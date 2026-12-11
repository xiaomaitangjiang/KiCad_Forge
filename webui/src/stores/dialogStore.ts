import { create } from 'zustand'
import type { CutIntent, PasteIntent } from '../editing/object-commands.ts'

export interface DeleteLibraryRequest {
  kind: 'component' | 'symbol'
  lib: { id: string; name: string; file_path?: string }
}

export interface ConfirmOptions {
  title?: string
  confirmLabel?: string
  danger?: boolean
}

export interface ConfirmState {
  open: boolean
  message: string
  title: string
  confirmLabel: string
  danger: boolean
}

const EMPTY_CONFIRM: ConfirmState = {
  open: false,
  message: '',
  title: '',
  confirmLabel: '',
  danger: true,
}

let toastTimer: ReturnType<typeof setTimeout> | undefined
let confirmResolver: ((answer: boolean) => void) | null = null

export interface DialogStoreState {
  toast: string
  duplicateScanOpen: boolean
  autoMatchOpen: boolean
  pluginsOpen: boolean
  pendingDeleteLib: DeleteLibraryRequest | null
  confirm: ConfirmState
  pasteIntent: PasteIntent | null
  pendingCut: CutIntent | null

  notify(message: string): void
  clearToast(): void
  setDuplicateScanOpen(open: boolean): void
  setAutoMatchOpen(open: boolean): void
  setPluginsOpen(open: boolean): void
  setPendingDeleteLib(request: DeleteLibraryRequest | null): void
  openConfirm(message: string, options?: ConfirmOptions): Promise<boolean>
  resolveConfirm(answer: boolean): void
  setPasteIntent(intent: PasteIntent | null): void
  setPendingCut(intent: CutIntent | null): void
  resetDialogs(): void
}

export const useDialogStore = create<DialogStoreState>((set) => ({
  toast: '',
  duplicateScanOpen: false,
  autoMatchOpen: false,
  pluginsOpen: false,
  pendingDeleteLib: null,
  confirm: EMPTY_CONFIRM,
  pasteIntent: null,
  pendingCut: null,

  notify(message: string) {
    set({ toast: message })
    clearTimeout(toastTimer)
    toastTimer = setTimeout(() => {
      toastTimer = undefined
      set({ toast: '' })
    }, 2800)
  },

  clearToast() {
    clearTimeout(toastTimer)
    toastTimer = undefined
    set({ toast: '' })
  },

  setDuplicateScanOpen(open: boolean) {
    set({ duplicateScanOpen: open })
  },

  setAutoMatchOpen(open: boolean) {
    set({ autoMatchOpen: open })
  },

  setPluginsOpen(open: boolean) {
    set({ pluginsOpen: open })
  },

  setPendingDeleteLib(request: DeleteLibraryRequest | null) {
    set({ pendingDeleteLib: request })
  },

  openConfirm(message: string, options: ConfirmOptions = {}) {
    if (confirmResolver) {
      confirmResolver(false)
      confirmResolver = null
    }
    return new Promise<boolean>((resolve) => {
      confirmResolver = resolve
      set({
        confirm: {
          open: true,
          message,
          title: options.title || '',
          confirmLabel: options.confirmLabel || '',
          danger: options.danger !== false,
        },
      })
    })
  },

  resolveConfirm(answer: boolean) {
    const resolve = confirmResolver
    confirmResolver = null
    set({ confirm: EMPTY_CONFIRM })
    resolve?.(answer)
  },

  setPasteIntent(intent: PasteIntent | null) {
    set({ pasteIntent: intent })
  },

  setPendingCut(intent: CutIntent | null) {
    set({ pendingCut: intent })
  },

  resetDialogs() {
    clearTimeout(toastTimer)
    toastTimer = undefined
    if (confirmResolver) {
      confirmResolver(false)
      confirmResolver = null
    }
    set({
      toast: '',
      duplicateScanOpen: false,
      autoMatchOpen: false,
      pluginsOpen: false,
      pendingDeleteLib: null,
      confirm: EMPTY_CONFIRM,
      pasteIntent: null,
      pendingCut: null,
    })
  },
}))

export const notify = (message: string) => useDialogStore.getState().notify(message)
export const openConfirm = (message: string, options?: ConfirmOptions) =>
  useDialogStore.getState().openConfirm(message, options)
