import { api, asApiError } from '../api.ts'
import { ClipboardError, buildEnvelope, copyEnvelope, parseEnvelope, readClipboardText } from './clipboard-model.ts'
import { cutSignature, envelopeMatchesCut, moveDirectItems } from './move-model.ts'
import type { HistoryReceipt, TransferItem } from './transfer.ts'

export type CutIntent = {token: string; items: TransferItem[]; signature: string; ids: string[]}
export type PasteIntent = { items: TransferItem[]; summary?: string; sourceLibraryId?: string } & (
  | { mode: 'paste'; token?: never }
  | { mode: 'move'; token: string }
)
interface ObjectCommands {
  selectAll(): void
  getIds(): string[]
  getCut(): CutIntent | null
  updateCut(intent: CutIntent | null): void
  setPasteIntent(intent: PasteIntent): void
  translate(key: string, params?: Record<string, unknown>): string
  afterHistoryApply(receipt: HistoryReceipt): Promise<void>
}

export function createObjectCommands({ selectAll, getIds, getCut, updateCut, setPasteIntent, translate, afterHistoryApply }: ObjectCommands) {
  return {
    selectAll: () => {
      selectAll()
      return { status: 'done', operation: 'selectAll' }
    },
    copy: async () => {
      // ED-030：只读源也允许复制。完整内容由宿主从源文件导出，前端只负责
      // 校验容量并写入带版本/种类的 envelope；不写 DB、不写源文件。
      const ids = getIds()
      const exported = await api.exportSymbols(ids)
      const items = Array.isArray(exported?.items) ? exported.items : []
      if (items.length === 0) throw new Error('export returned no symbols')
      const summary = translate('topbar.clipboardSummary', { count: items.length })
      const envelope = buildEnvelope(items, { summary })
      await copyEnvelope(envelope)
      return { status: 'done', operation: 'copy', count: items.length }
    },
    cut: async () => {
      // ED-040：剪切只建立宿主会话内的移动意图，不删源、不改文件/DB。
      const ids = getIds()
      const previous = getCut()
      if (previous?.token) api.clearCut(previous.token).catch(() => {})
      let cut
      try {
        cut = await api.cutSymbols(ids)
      } catch (failure) {
        const cause = asApiError(failure)
        // 命令服务只认 code；HTTP 层把服务端错误码放在 payload.code。
        cause.code = typeof cause.payload?.code === "string" ? cause.payload.code : 'cut_failed'
        throw cause
      }
      if (!cut?.ok) {
        const failure = new Error(cut?.error || translate('topbar.cutFailed', { error: '' }))
        Object.assign(failure, {code: cut?.code})
        throw failure
      }
      const items = Array.isArray(cut.items) ? cut.items : []
      const summary = cut.summary || translate('topbar.clipboardSummary', { count: items.length })
      const envelope = buildEnvelope(items, { summary })
      try {
        await copyEnvelope(envelope)
      } catch (cause) {
        // 剪贴板写失败时释放 token：源对象仍完整，界面上不留假待移动标记。
        api.clearCut(cut.token).catch(() => {})
        throw cause
      }
      const intent = {
        token: cut.token,
        items,
        signature: cutSignature(items),
        ids: moveDirectItems(items).flatMap(item => item.uuid ? [item.uuid] : []),
      }
      updateCut(intent)
      return { status: 'done', operation: 'cut', count: intent.ids.length }
    },
    paste: async () => {
      // 在用户事件里才读剪贴板；无前缀的普通文本不是符号内容。
      const text = await readClipboardText()
      if (!text) throw new ClipboardError('clipboardEmpty', 'clipboard is empty')
      const envelope = parseEnvelope(text)
      if (!envelope) throw new ClipboardError('clipboardFormat', 'clipboard has no symbol payload')
      const cut = getCut()
      if (cut && envelopeMatchesCut(envelope, cut)) {
        // 剪贴板仍是剪切时那份 → 走移动；真正删除源由宿主在提交时一次完成。
        setPasteIntent({
          mode: 'move', token: cut.token, items: cut.items,
          summary: translate('topbar.moveSummary', { count: cut.ids.length }),
          sourceLibraryId: cut.items.find(item => !item.dependency)?.library_id || '',
        })
        return { status: 'done', operation: 'paste', deferred: true, count: cut.ids.length }
      }
      if (cut) {
        // 剪贴板被换掉：源对象保留，本地待移动标记作废（ED-044）。
        updateCut(null)
        api.clearCut(cut.token).catch(() => {})
      }
      setPasteIntent({ mode: 'paste', items: envelope.items, summary: envelope.summary })
      // 目标与冲突由对话框确认，命令本身先返回 deferred，不重复提交。
      return { status: 'done', operation: 'paste', deferred: true, count: envelope.items.length }
    },
    undo: async () => {
      let outcome
      try {
        outcome = await api.undoEdit()
      } catch (failure) {
        const cause = asApiError(failure)
        cause.code = typeof cause.payload?.code === "string" ? cause.payload.code : 'history_failed'
        throw cause
      }
      await afterHistoryApply(outcome)
      return { status: 'done', operation: 'undo', count: outcome?.count ?? 0 }
    },
    redo: async () => {
      let outcome
      try {
        outcome = await api.redoEdit()
      } catch (failure) {
        const cause = asApiError(failure)
        cause.code = typeof cause.payload?.code === "string" ? cause.payload.code : 'history_failed'
        throw cause
      }
      await afterHistoryApply(outcome)
      return { status: 'done', operation: 'redo', count: outcome?.count ?? 0 }
    },
  }
}
