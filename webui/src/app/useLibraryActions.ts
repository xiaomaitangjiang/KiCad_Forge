import { useCallback, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api, asApiError } from '../api.ts'
import { removeFromSelection } from '../editing/selection-model.ts'
import type { ComponentType } from '../lib/typeMetadata.ts'
import type { InstalledPlugin } from '../models/workspace.ts'
import type { SymbolRow } from '../models/symbol-response.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import type { useObjectEditing } from '../hooks/useObjectEditing.ts'
import { useConfirmDialog } from './useConfirmDialog.ts'
import type { AppData } from './useAppData.ts'

type DeleteRequest = {kind: 'component' | 'symbol'; lib: {id: string; name: string; file_path?: string}}
export function useLibraryActions(data: AppData, editing: ReturnType<typeof useObjectEditing>, toastMsg: (message: string) => void) {
  const { t } = useTranslation()
  const { refreshEditHistory, editWrites: { begin: beginAppObjectWrite, end: endAppObjectWrite } } = editing
  const { loadStatus } = data.counts
  const { loadLibraries } = data.library
  const { loadPlugins } = data.extensions
  const { mutate: mutateCompType } = data.types
  const { browser, setSelection, setTargetLib, refreshSymbols } = data.list
  const [showPlugins, setShowPlugins] = useState(false)
  const [pendingDeleteLib, setPendingDeleteLib] = useState<DeleteRequest | null>(null)  // DeleteLibraryModal pending

  const { confirmState, showConfirm, handleConfirmYes, handleConfirmNo } = useConfirmDialog()

  const confirmDeleteLib = useCallback(async (deleteFile: boolean) => {
    const req = pendingDeleteLib
    if (!req) return
    setPendingDeleteLib(null)
    const { kind, lib } = req
    // 只有被删的正好是当前选中的库才清目标库：关键词始终保留，
    // 删别的库不该把用户的查询一起清掉。
    const dropTarget = () => { if (browser.getSnapshot().query.library === lib.id) setTargetLib('') }
    if (kind === 'symbol') {
      const r = await api.deleteLibrary(lib.id, deleteFile)
      if (r?.ok) {
        toastMsg(deleteFile
          ? t('toast.deleted', { name: lib.name, extra: r.deleted_file ? ' (+file)' : '' })
          : t('toast.removed', { name: lib.name }))
        loadLibraries(); dropTarget(); refreshSymbols()
      } else toastMsg(r?.error || t('toast.failedUnknown'))
    } else {
      const r = await api.saveCompLibrary({ action: 'remove', id: lib.id })
      if (r?.ok) {
        toastMsg(t('toast.removed', { name: lib.name }))
        loadLibraries(); dropTarget(); refreshSymbols()
      } else toastMsg(r?.error || t('toast.failedUnknown'))
    }
  }, [browser, pendingDeleteLib, t, toastMsg, loadLibraries, refreshSymbols, setTargetLib])

  async function deleteSymbol(sym: SymbolRow) {
    if (!(await showConfirm(t('confirm.deleteSymbol', { name: sym.name })))) return
    if (!beginAppObjectWrite()) return
    try {
      const r = await api.deleteSymbol(sym.id)
      if (r?.ok) {
        toastMsg(t('toast.deleted', { name: '', extra: '' }))
        setSelection(removeFromSelection(browser.getSnapshot().selection, sym.id))
        refreshSymbols(); loadStatus(); refreshEditHistory()
      }
      else toastMsg(r?.error || t('toast.failedUnknown'))
    } catch (cause) {
      toastMsg(asApiError(cause).message || t('toast.failedUnknown'))
    } finally { endAppObjectWrite() }
  }

  function requestDeleteLibrary(request: DeleteRequest) { setPendingDeleteLib(request) }
  async function togglePluginEnabled(plugin: InstalledPlugin) {
    const next = plugin.enabled === false
    try {
      await appPluginRuntime.loader.setEnabled(plugin.id, next)
      await loadPlugins()
      toastMsg(t(next ? 'plugin.enabled' : 'plugin.disabled'))
    } catch (error) {
      toastMsg(asApiError(error).message)
    }
  }

  // 元件类型页的写入入口：弹窗和中心页共用同一套成功/失败回报。
  const saveComponentType = useCallback(async (payload: Parameters<typeof mutateCompType>[0]) => {
    const r = await mutateCompType(payload)
    if (r.ok && payload.action === 'add') toastMsg(t('toast.added', { name: payload.name }))
    return r
  }, [mutateCompType, toastMsg, t])
  const removeComponentType = useCallback(async (item: ComponentType) => {
    const r = await mutateCompType({ action: 'remove', id: item.id })
    if (r.ok) toastMsg(t('toast.removed', { name: item.name }))
    // 待刷新/无有效快照时写入被冻结：如实说明没有提交，而不是报一个假失败
    else if (r.blocked) toastMsg(r.error || t('types.writeBlocked'))
    // 被引用的类型不能删：引用数量如实回报
    else toastMsg(r.references ? t('toast.typeInUse', { count: r.references }) : (r.error || t('toast.failedUnknown')))
    return r
  }, [mutateCompType, toastMsg, t])
  return { showPlugins, setShowPlugins, pendingDeleteLib, setPendingDeleteLib, confirmState,
    showConfirm, handleConfirmYes, handleConfirmNo, confirmDeleteLib, deleteSymbol,
    requestDeleteLibrary, togglePluginEnabled, saveComponentType, removeComponentType }
}
