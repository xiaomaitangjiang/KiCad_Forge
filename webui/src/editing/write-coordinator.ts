interface WriteGate {
  isWriteBusy(): boolean
  isWriteUncertain(): boolean
  setExternalBusy(value: boolean): void
  clearWriteUncertain(): void
}

interface Readbacks {
  history(): Promise<{ status: string }>
  libraries(): Promise<unknown>
  symbols(): Promise<unknown>
  notify(key: 'topbar.editBusy' | 'topbar.editUnknown' | 'topbar.editUnknownRecovered'): void
}

export function createEditWriteCoordinator(runtime: WriteGate, reads: Readbacks) {
  let held = false
  let reconciliation: Promise<boolean> | null = null

  function reconcile() {
    if (reconciliation) return reconciliation
    reconciliation = Promise.allSettled([
      Promise.resolve().then(reads.history),
      Promise.resolve().then(reads.libraries),
      Promise.resolve().then(reads.symbols),
    ]).then(([history]) => {
      const recovered = history.status === 'fulfilled' && history.value?.status === 'published'
      if (recovered) runtime.clearWriteUncertain()
      reads.notify(recovered ? 'topbar.editUnknownRecovered' : 'topbar.editUnknown')
      return recovered
    }).finally(() => { reconciliation = null })
    return reconciliation
  }

  return {
    reconcile,
    begin() {
      if (held || runtime.isWriteBusy()) { reads.notify('topbar.editBusy'); return false }
      if (runtime.isWriteUncertain()) { reads.notify('topbar.editUnknown'); void reconcile(); return false }
      held = true
      runtime.setExternalBusy(true)
      return true
    },
    end() {
      held = false
      runtime.setExternalBusy(false)
    },
  }
}
