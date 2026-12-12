import { useReducer, useEffect, useRef } from 'react'
import { useTranslation } from 'react-i18next'
import { api } from '../api.ts'
import { desktopEvents } from '../lib/desktopEvents.ts'
import Icon from '../ui/Icon.tsx'
import { Modal } from './Dialog.tsx'

// ---- Import Progress Modal ----
const IMPORT_PHASES = new Set([
  'scanning', 'symbols_parse', 'symbols_import', 'footprints_parse', 'footprints', 'models',
  'linking', 'done', 'idle', 'failed', 'cancelled',
])
interface Progress { phase: string; completed: number; total: number }
interface ImportStatus { importing: boolean; progress?: Progress }
interface ImportProblem { key: string; params?: {status: number} }
const isFileCount = (value: unknown): value is number => typeof value === 'number' && Number.isSafeInteger(value) && value >= 0
function validImportStatus(value: unknown): value is ImportStatus {
  if (!value || typeof value !== 'object' || Array.isArray(value) || !('importing' in value) || typeof value.importing !== 'boolean') return false
  if ('progress' in value) {
    const progress = value.progress
    if (!progress || typeof progress !== 'object' || Array.isArray(progress)
      || !('phase' in progress) || typeof progress.phase !== 'string' || !IMPORT_PHASES.has(progress.phase)
      || !('completed' in progress) || !isFileCount(progress.completed)
      || !('total' in progress) || !isFileCount(progress.total)
      || (progress.total > 0 && progress.completed > progress.total)) return false
  }
  return true
}

export function ImportingModal({ onDone, events = desktopEvents }: {onDone?(observedImport: boolean): void; events?: typeof desktopEvents}) {
  const { t } = useTranslation()
  interface View { progress: Progress | null; error: ImportProblem | null; hidden: boolean }
  const [{ progress, error, hidden }, update] = useReducer(
    (state: View, patch: Partial<View>) => ({ ...state, ...patch }),
    { progress: null, error: null, hidden: false },
  )
  const latestOnDone = useRef(onDone)
  latestOnDone.current = onDone

  useEffect(() => {
    let active = true
    let timer: ReturnType<typeof setTimeout> | undefined
    let observedImport = false
    let reading = false
    let reread = false
    let generation = 0
    const controller = new AbortController()
    function adopt(status: ImportStatus) {
      update(status.progress ? { progress: status.progress, error: null } : { error: null })
      if (status.importing) { observedImport = true; return }
      stop()
      update({ hidden: true })
      latestOnDone.current?.(observedImport || Boolean(status.progress))
    }
    async function read() {
      if (!active) return
      clearTimeout(timer)
      if (reading) { reread = true; return }
      reading = true
      const current = generation
      let problem = null
      let status: unknown
      try {
        const response = await fetch('/api/import-status', { signal: controller.signal, cache: 'no-store' })
        if (!response.ok) {
          problem = { key: 'importProgress.httpFailed', params: { status: response.status } }
        } else {
          status = await response.json()
          if (!validImportStatus(status)) {
            problem = { key: 'importProgress.invalidResponse' }
          }
        }
      } catch {
        problem = { key: 'importProgress.readFailed' }
      }
      reading = false
      if (active && current === generation) {
        if (problem) update({ error: problem })
        else if (validImportStatus(status)) adopt(status)
      }
      if (!active) return
      if (reread) { reread = false; void read() }
      else if (!events.isConnected()) timer = setTimeout(read, 2000)
    }
    const unsubscribe = events.subscribe((event: {type: string; data?: Record<string, unknown>}) => {
      if (event.type === 'connected' || event.type === 'disconnected') {
        generation += 1
        void read()
      } else if (event.type === 'import.progress' && event.data) {
        const { importing, phase, completed, total } = event.data
        const status = { importing, progress: { phase, completed, total } }
        if (!validImportStatus(status)) return
        generation += 1
        if (reading) reread = true
        observedImport = true
        adopt(status)
      }
    })
    function stop() {
      active = false
      clearTimeout(timer)
      controller.abort()
      unsubscribe()
    }
    void read()
    return stop
  }, [events])

  if (hidden) return null

  return (
    <Modal title={t('app.importingTitle')} onClose={() => update({ hidden: true })}>
      <div className="import-progress" style={{textAlign:'center',padding:20}}>
        <p style={{fontSize:14,color:'var(--text2)',marginBottom:16}}>
          {t('app.importingHint')}
        </p>
        <div role="status" aria-live="polite" style={{marginBottom:20}}>
          <p style={{fontWeight:600,marginBottom:6}}>
            {progress ? t(`importProgress.phases.${progress.phase}`) : t('importProgress.waitingProgress')}
          </p>
          {progress && <>
            <p style={{fontSize:13,color:'var(--text2)',marginBottom:8}}>
              {t(progress.total > 0 ? 'importProgress.filesProgress' : 'importProgress.filesProcessed', {
                completed: progress.completed.toLocaleString(), total: progress.total.toLocaleString(),
              })}
            </p>
            {progress.total > 0
              ? <progress aria-label={t('importProgress.fileProgress')} max={progress.total} value={progress.completed} style={{width:'100%',maxWidth:360}} />
              : <progress aria-label={t('importProgress.fileProgress')} style={{width:'100%',maxWidth:360}} />}
          </>}
        </div>
        {error && <p role="alert" style={{fontSize:12,color:'var(--red)',marginTop:12}}>{t(error.key, error.params)}</p>}
        <p style={{fontSize:11,color:'var(--text3)',marginTop:12}}>
          {t('app.waitHint')}
        </p>
      </div>
    </Modal>
  )
}

import { useMemo } from 'react'
import { useForm } from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { createSymbolLibrarySchema, type CreateSymbolLibraryValues } from '../forms/schemas.ts'
import { notify } from '../stores/dialogStore.ts'

// ---- Create Library Modal ----
export function CreateLibraryModal({ onClose, loadLibraries, toastMsg = notify }: {onClose(): void; loadLibraries(): void; toastMsg?(message: string): void}) {
  const { t } = useTranslation()
  const requiredMsg = t('toast.required', { label: t('settings.libName') })
  const schema = useMemo(() => createSymbolLibrarySchema(requiredMsg), [requiredMsg])
  const { register, handleSubmit, setValue } = useForm<CreateSymbolLibraryValues>({
    defaultValues: { name: '', symbol_path: '', footprint_path: '' },
    resolver: zodResolver(schema),
  })

  async function browse(field: 'symbol_path' | 'footprint_path') {
    try {
      const r = await api.pickFolder()
      if (r?.path) setValue(field, r.path, { shouldDirty: true })
    } catch (error) {
      toastMsg(t('settings.browseFailed', { error: error instanceof Error ? error.message : t('toast.failedUnknown') }))
    }
  }

  async function onValid(values: CreateSymbolLibraryValues) {
    const trimmed = values.name.trim()
    const r = await api.createLibrary(trimmed)
    if (r?.ok) {
      toastMsg(t('toast.added', { name: trimmed })); loadLibraries(); onClose()
    } else toastMsg(r?.error || t('toast.failedUnknown'))
  }

  function onInvalid(errors: { name?: { message?: string } }) {
    toastMsg(errors.name?.message || requiredMsg)
  }

  return (
    <Modal title={t('sidebar.newLibrary')} onClose={onClose}>
      <form onSubmit={handleSubmit(onValid, onInvalid)} noValidate>
        <div className="form-group">
          <label>{t('settings.libName')} *</label>
          <input autoFocus placeholder={t('settings.namePlaceholder')} {...register('name')} />
        </div>
        <div className="form-group">
          <label>{t('settings.symbolPath')}</label>
          <div className="settings-path-field">
            <input className="is-mono" placeholder="D:\KiCad\Symbols" {...register('symbol_path')} />
            <button type="button" className="btn btn-sm settings-browse-btn"
              onClick={() => browse('symbol_path')}>
              <Icon name="folder" size={13} />
              <span>{t('settings.browse')}</span>
            </button>
          </div>
        </div>
        <div className="form-group">
          <label>{t('settings.footprintPath')}</label>
          <div className="settings-path-field">
            <input className="is-mono" placeholder="D:\KiCad\Footprints" {...register('footprint_path')} />
            <button type="button" className="btn btn-sm settings-browse-btn"
              onClick={() => browse('footprint_path')}>
              <Icon name="folder" size={13} />
              <span>{t('settings.browse')}</span>
            </button>
          </div>
        </div>
        <div className="btn-row">
          <button type="button" className="btn-ghost" onClick={onClose}>{t('plugin.cancel')}</button>
          <button type="submit" className="btn-primary">{t('types.add')}</button>
        </div>
      </form>
    </Modal>
  )
}
