import type { LibraryMutation } from '../../models/api-requests.ts'
import type { ComponentLibrary, WorkspaceSettings, ActionReceipt, InstalledPlugin } from '../../models/workspace.ts'
import { asApiError } from '../../api.ts'
import { useState, useEffect, useRef } from 'react'
import { useTranslation } from 'react-i18next'
import { api } from '../../api.ts'
import { notify } from '../../stores/dialogStore.ts'
export interface SettingsProps {
  settings: WorkspaceSettings
  setSettings(value: WorkspaceSettings): void
  compLibraries: ComponentLibrary[]
  loadCompLibraries(): void
  onClose(): void
  refreshSymbols(): void
  loadLibraries(): void
  loadStatus(): void
  toastMsg?(message: string): void
  showConfirm(message: string): Promise<boolean>
  onRequestDelete(value: { kind: 'component'; lib: ComponentLibrary }): void
  onOpenTool?(key: string): void
  onTogglePlugin?(plugin: InstalledPlugin): void
  workspaceId?: string | null
  dark?: boolean
  onToggleTheme?(): void
  inline?: boolean
  plugins?: InstalledPlugin[]
  loadPlugins?(): void
}

export function useSettingsActions({ loadCompLibraries, refreshSymbols, loadLibraries, loadStatus, toastMsg = notify, showConfirm, onRequestDelete, settings, setSettings, onClose }: SettingsProps) {
  const [editingId, setEditingId] = useState<string | null>(null)  // which library is being edited
  const [draftName, setDraftName] = useState('')
  const [draftSym, setDraftSym] = useState('')
  const [draftFp, setDraftFp] = useState('')
  const [draftM3d, setDraftM3d] = useState('')
  const [nameError, setNameError] = useState('')
  const [busy, setBusy] = useState('')
  const [actionError, setActionError] = useState('')
  const operationRef = useRef('')
  const mountedRef = useRef(true)
  const { t } = useTranslation()

  useEffect(() => {
    mountedRef.current = true
    return () => { mountedRef.current = false }
  }, [])

  const requireSuccess = (result: ActionReceipt) => {
    if (result && typeof result === 'object' && !Array.isArray(result) && result.ok === true) return
    throw Object.assign(new Error(typeof result?.error === 'string' && result.error
      ? result.error : t('settings.invalidResponse')), { payload: result })
  }
  // 同步占位覆盖尚未重绘的连点，也覆盖另一页签里的导入入口。
  // 关闭窗口不会取消已发送的任务；卸载后的回包不能关闭后来打开的新窗口。
  const runOperation = async (operation: string, task: () => Promise<void>) => {
    if (operationRef.current || !mountedRef.current) return
    operationRef.current = operation
    setBusy(operation)
    setActionError('')
    try {
      await task()
    } catch (cause) {
      const error = asApiError(cause)
      const detail = error?.kind === 'network' ? t('settings.networkError')
        : error?.kind === 'parse' ? t('settings.invalidResponse')
        : error?.message || t('toast.failedUnknown')
      const pathError = error?.payload?.error_code === 'invalid_library_path'
        && error?.payload?.field === 'footprint_path'
      if (mountedRef.current) setActionError(pathError ? `${t('settings.footprintPathError')}\n${detail}` : detail)
    } finally {
      operationRef.current = ''
      if (mountedRef.current) setBusy('')
    }
  }

  const startEdit = (lib: ComponentLibrary) => {
    if (operationRef.current) return
    if (lib.locked) { toastMsg(t('toast.locked')); return }
    setActionError('')
    setNameError('')
    setEditingId(lib.id)
    setDraftName(lib.name)
    setDraftSym(lib.symbol_path || '')
    setDraftFp(lib.footprint_path || '')
    setDraftM3d(lib.model_3d_path || '')
  }
  const cancelEdit = () => { setEditingId(null); setNameError('') }

  const browseFolder = async (setter: (value: string) => void) => {
    try {
      const r = await api.pickFolder()
      if (r?.path) setter(r.path)
    } catch (cause) {
      const error = asApiError(cause)
      toastMsg(t('settings.browseFailed', { error: error?.message || t('toast.failedUnknown') }))
    }
  }

  const saveLib = () => {
    if (operationRef.current) return
    if (!draftName.trim()) {
      const msg = t('toast.required', { label: t('settings.libName') })
      setNameError(msg)
      setActionError(msg)
      return
    }
    setNameError('')
    if (editingId === null) return
    const body: LibraryMutation = editingId === 'new'
      ? { action: 'add', name: draftName.trim(), symbol_path: draftSym, footprint_path: draftFp, model_3d_path: draftM3d }
      : { action: 'update', id: editingId, name: draftName.trim(), symbol_path: draftSym, footprint_path: draftFp, model_3d_path: draftM3d }
    return runOperation('saving', async () => {
      const r = await api.saveCompLibrary(body)
      if (!mountedRef.current) return
      requireSuccess(r)
      cancelEdit(); loadCompLibraries(); toastMsg(t(editingId === 'new' ? 'toast.added' : 'toast.saved', { name: draftName }))
    })
  }

  // Remove (unregister) a component library from the DB. Locked libraries
  // can also be removed — this only clears the DB registration and does NOT
  // touch the user's local .kicad_sym files on disk.
  // Two-step via DeleteLibraryModal. This entry removes a *component*
  // library (registration only — no files are touched).
  const removeLib = (lib: ComponentLibrary) => { if (!operationRef.current) onRequestDelete({ kind: 'component', lib }) }

  // Toggle library lock; official KiCad libs cannot be unlocked
  const toggleLock = (lib: ComponentLibrary) => {
    if (operationRef.current) return
    if (lib.is_protected) { toastMsg(t('settings.officialLocked')); return }
    return runOperation('saving', async () => {
      const r = await api.saveCompLibrary({ action: 'update', id: lib.id, locked: !lib.locked })
      if (!mountedRef.current) return
      requireSuccess(r)
      loadCompLibraries(); toastMsg(t(lib.locked ? 'settings.unlocked' : 'settings.locked'))
    })
  }

  const importAll = () => runOperation('importing', async () => {
    const r = await api.saveCompLibrary({ action: 'import' })
    requireSuccess(r)
    // 工作空间按符号库归属过滤元件；导入新子库后必须同时刷新库列表。
    // 全局刷新读取的是最新查询，即使用户已关闭设置也要发布导入结果。
    refreshSymbols(); loadLibraries(); loadStatus()
    if (!mountedRef.current) return
    toastMsg(t('toast.saved', { symbols: r.imported_symbols || 0, footprints: r.imported_footprints || 0 }))
    onClose()
  })

  const resetDatabase = async () => {
    if (operationRef.current || !(await showConfirm(t('confirm.resetDb')))) return
    return runOperation('saving', async () => {
      const r = await api.resetDb()
      if (!mountedRef.current) return
      requireSuccess(r)
      toastMsg(r.message)
    })
  }

  // 打开设置时加载元件库列表
  useEffect(() => { loadCompLibraries() }, []) // eslint-disable-line

  function startNew() {
    if (operationRef.current) return
    setActionError('')
    setNameError('')
    setEditingId('new')
    setDraftName('')
    setDraftSym('')
    setDraftFp('')
    setDraftM3d('')
  }
  function saveWriteId(v: boolean) {
    runOperation('saving', async () => {
      const r = await api.saveConfig({write_kf_id_to_file: v})
      if (!mountedRef.current) return
      requireSuccess(r)
      setSettings({...settings, write_kf_id_to_file: v})
    })
  }
  return {
    editingId, busy, draftName, draftSym, draftFp, draftM3d, nameError, setDraftName, setDraftSym,
    setDraftFp, setDraftM3d, setNameError, saveLib, cancelEdit, browseFolder, startEdit,
    toggleLock, removeLib, startNew, importAll, resetDatabase, saveWriteId, actionError
  }
}

export type SettingsActions = ReturnType<typeof useSettingsActions>
