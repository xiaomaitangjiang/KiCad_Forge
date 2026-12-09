import type { TypeMutation } from '../models/api-requests.ts'
import type { ComponentType } from '../lib/typeMetadata.ts'
type Save = (payload: TypeMutation) => Promise<{ ok: boolean; busy?: boolean; blocked?: boolean; error?: string } | undefined>
interface EditorProps {
  mode: 'add' | 'edit'
  entry?: ComponentType
  onClose(): void
  onSubmit: Save
  onBusyChange?(busy: boolean): void
  canWrite?: boolean
  blockReason?: string
}
interface TypesProps {
  title: string
  items: ComponentType[]
  onClose(): void
  onRemove(item: ComponentType): Promise<unknown>
  onSave: Save
  loading?: boolean
  loadError?: string | null
  stale?: boolean
  onRetryLoad?(): void
  canWrite?: boolean
  onOpenMatching?(): void
  onClassify?(): void
  inline?: boolean
}
import { useState, useRef, useCallback } from 'react'
import { useTranslation } from 'react-i18next'
import CenterPage from '../workbench/CenterPage.tsx'
import Icon from '../ui/Icon.tsx'
import { TYPE_ICON_PLACEHOLDER, TYPE_ICON_MAX_BYTES, iconByteLength, normalizeColor, validateColorInput, validateIconInput, buildTypePatch, buildAddPayload, patchHasChanges, changedTypeFields } from '../lib/typeMetadata.ts'
import { Modal } from './Dialog.tsx'

export function TypeEditorModal({ mode, entry, onClose, onSubmit, onBusyChange, canWrite = true, blockReason = '' }: EditorProps) {
  const { t } = useTranslation()
  const editing = mode === 'edit'
  const [name, setName] = useState(entry?.name || '')
  const [icon, setIcon] = useState(entry?.icon || '')
  const [color, setColor] = useState(entry?.color || '')
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState('')
  const submitLock = useRef(false)
  const savingRef = useRef(false)

  const setBusy = (next: boolean) => {
    savingRef.current = next
    setSaving(next)
    onBusyChange?.(next)
  }
  // 写入在飞时 X / 遮罩 / Escape / 取消全部冻结（savingRef 同步生效，
  // 不依赖 state 何时刷新）——否则旧写入的成功回包会关掉用户后来打开的表单
  const requestClose = () => { if (savingRef.current) return; onClose() }

  // 原生取色器只接受 #RRGGBB：历史颜色不是该格式时显示默认值，
  // 但草稿仍保留原值 —— 没动颜色就不提交颜色，改名不会顺手改色。
  const pickerValue = normalizeColor(color) || '#000000'
  const colorLabel = normalizeColor(color) || t('types.noColor')
  const blocked = !canWrite

  async function submit() {
    if (submitLock.current) return
    const trimmed = name.trim()
    if (!trimmed) { setError(t('types.required.name')); return }
    if (!editing) {
      // 新增：全部字段都要过校验（没有「没动所以跳过」的余地）
      if (validateIconInput(icon)) {
        setError(t('types.invalid.icon', { bytes: iconByteLength(icon), max: TYPE_ICON_MAX_BYTES }))
        return
      }
      if (validateColorInput(color)) { setError(t('types.invalid.color')); return }
    } else {
      // 编辑：只校验这次真正会写下去的字段。先按原文比出变化，再校验新值 ——
      // 只对补丁里存在的字段做校验会让「改成非法值」被当成没改而静默丢弃。
      const changes = changedTypeFields(entry ?? {}, { name, icon, color })
      if ('icon' in changes && validateIconInput(changes.icon)) {
        setError(t('types.invalid.icon', { bytes: iconByteLength(changes.icon), max: TYPE_ICON_MAX_BYTES }))
        return
      }
      if ('color' in changes && validateColorInput(changes.color)) {
        setError(t('types.invalid.color'))
        return
      }
    }
    const payload = editing
      ? buildTypePatch(entry ?? {}, { name, icon, color })
      : buildAddPayload({ name, icon, color })
    // 编辑没有任何字段变化：不算保存，也不发请求
    if (editing && !patchHasChanges(payload)) { onClose(); return }
    submitLock.current = true
    setBusy(true)
    setError('')
    try {
      const result = await onSubmit(payload)
      if (!result || result.busy) return      // 已经有写入在飞：等它，不重复提交
      if (!result.ok) {
        setError(result.error || (result.blocked ? t('types.writeBlocked') : t('toast.failedUnknown')))
        return
      }
      onClose()
    } finally {
      submitLock.current = false
      setBusy(false)
    }
  }

  return (
    <Modal title={editing ? t('types.editTitle', { name: entry?.name || '' }) : t('types.addTitle')}
      onClose={requestClose} onEscape={requestClose}>
      <div className="type-form">
        <label className="type-field">
          <span className="type-field-label">{t('types.name')}</span>
          <input className="type-input" data-testid="type-name" value={name} disabled={saving}
            onChange={e => { setName(e.target.value); setError('') }} />
        </label>

        <div className="type-field">
          <label className="type-field-label" htmlFor="type-editor-icon">{t('types.icon')}</label>
          <div className="type-icon-row">
            {/* 预览只是装饰：真正的描述是字段标签 + 提示文字 */}
            <span className="type-icon-preview" aria-hidden="true"
              style={normalizeColor(color) ? { color: normalizeColor(color) ?? undefined } : undefined}>
              {icon || TYPE_ICON_PLACEHOLDER}
            </span>
            <input id="type-editor-icon" className="type-input" value={icon} disabled={saving}
              aria-describedby="type-editor-icon-hint" maxLength={TYPE_ICON_MAX_BYTES}
              onChange={e => { setIcon(e.target.value); setError('') }} />
          </div>
          <p id="type-editor-icon-hint" className="type-hint">
            {t('types.iconHint', { max: TYPE_ICON_MAX_BYTES })}
          </p>
        </div>

        <div className="type-field">
          <label className="type-field-label" htmlFor="type-editor-color">{t('types.color')}</label>
          <div className="type-color-row">
            <input id="type-editor-color" type="color" className="type-color-input" value={pickerValue}
              disabled={saving} aria-describedby="type-editor-color-hint"
              onChange={e => { setColor(e.target.value); setError('') }} />
            <span id="type-editor-color-hint" className="type-color-value" data-testid="type-color-value">
              {colorLabel}
            </span>
            <button type="button" className="btn-ghost" data-testid="type-clear-color" disabled={saving}
              onClick={() => { setColor(''); setError('') }}>{t('types.clearColor')}</button>
          </div>
        </div>

        {/* 快照不可写（已保存待刷新 / 还没加载出有效表）：说清原因，草稿留着 */}
        {blocked && !error && (
          <div className="type-error" role="status" data-testid="type-editor-blocked">
            {blockReason || t('types.writeBlocked')}
          </div>
        )}
        {error && <div className="type-error" role="alert" data-testid="type-editor-error">{error}</div>}
      </div>
      <div className="btn-row" style={{ marginTop: 16, display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
        <button className="btn-ghost" data-testid="type-editor-cancel" disabled={saving} onClick={requestClose}>
          {t('types.cancel')}
        </button>
        <button className="btn-primary" data-testid="type-save" disabled={saving || blocked} onClick={submit}>
          {saving ? t('types.saving') : t('types.save')}
        </button>
      </div>
    </Modal>
  )
}

// ---- Type Modal ----
export function TypeModal({
  title, items, onClose, onRemove, onSave,
  loading, loadError, stale, onRetryLoad, canWrite = true,
  onOpenMatching, onClassify, inline = false,
}: TypesProps) {
  const [query, setQuery] = useState('')
  const [editor, setEditor] = useState<Pick<EditorProps, "mode" | "entry"> | null>(null)   // null | { mode, entry }
  const [pendingRemove, setPendingRemove] = useState('')
  const [editorBusy, setEditorBusy] = useState(false)
  const removeLock = useRef(false)
  const editorBusyRef = useRef(false)
  const { t } = useTranslation()
  const filter = query.trim().toLowerCase()
  const list = (Array.isArray(items) ? items : []).filter(item =>
    !filter || item.name?.toLowerCase().includes(filter) || item.id?.toLowerCase().includes(filter))
  // 快照不可写：已保存待刷新（只能重读）或还没有有效类型表 ——
  // 写入入口一律冻结，别让用户对着一份旧快照再写一次
  const writeBlocked = !canWrite
  const blockReason = stale
    ? (loadError ? t('types.savedRefreshFailed', { error: loadError }) : t('types.savedPendingRefresh'))
    : t('types.notWritable')

  const closeEditor = useCallback(() => {
    editorBusyRef.current = false
    setEditorBusy(false)
    setEditor(null)
  }, [])
  const handleEditorBusy = useCallback((busy: boolean) => {
    editorBusyRef.current = busy
    setEditorBusy(busy)
  }, [])
  // X / 遮罩：写入在飞时整体冻结（子编辑器也是这张弹窗的一部分），
  // 否则连编辑器一起关掉。Escape 只关最内层，交给下面对 onEscape 的处理。
  const requestParentClose = useCallback(() => {
    if (editorBusyRef.current) return
    closeEditor()
    onClose()
  }, [closeEditor, onClose])
  const requestParentEscape = useCallback(() => {
    if (editorBusyRef.current) return
    if (editor) { closeEditor(); return }
    onClose()
  }, [editor, closeEditor, onClose])

  async function handleRemove(item: ComponentType) {
    if (writeBlocked || removeLock.current) return   // 删除期间冻结重复操作
    removeLock.current = true
    setPendingRemove(item.id)
    try {
      await onRemove(item)
    } finally {
      removeLock.current = false
      setPendingRemove('')
    }
  }

  async function handleSubmit(payload: Parameters<Save>[0]) {
    if (!onSave) return { ok: false, error: t('toast.failedUnknown') }
    return onSave(payload)
  }

  const Frame = inline ? CenterPage : Modal
  return (
    <Frame title={title} onClose={requestParentClose} onEscape={requestParentEscape}
      className={inline ? 'types-page' : ''}>
      {/* 已保存但快照没刷新到位：明确说「已保存」，只提供重新读取，绝不让用户再写一次 */}
      {stale && (
        <div className="type-notice" role="status" data-testid="types-stale">
          <span>{loadError
            ? t('types.savedRefreshFailed', { error: loadError })
            : t('types.savedPendingRefresh')}</span>
          <button className="btn-ghost" data-testid="types-retry-load" disabled={!!loading}
            onClick={() => onRetryLoad?.()}>{t('types.retryLoad')}</button>
        </div>
      )}
      {/* 读取失败 ≠ 空类型表：保留上一次快照，把原因和重试入口摆出来 */}
      {!stale && loadError && (
        <div className="type-notice error" role="alert" data-testid="types-load-failed">
          <span>{t('types.loadFailed', { error: loadError })}</span>
          <button className="btn-ghost" data-testid="types-retry-load" disabled={!!loading}
            onClick={() => onRetryLoad?.()}>{t('types.retryLoad')}</button>
        </div>
      )}
      {/* 还没有有效快照（首次读取失败/还在加载）：写入不可用，原因说清楚 */}
      {writeBlocked && !stale && !loadError && (
        <div className="type-notice" role="status" data-testid="types-not-writable">
          <span>{t('types.notWritable')}</span>
          <button className="btn-ghost" data-testid="types-retry-load" disabled={!!loading}
            onClick={() => onRetryLoad?.()}>{t('types.retryLoad')}</button>
        </div>
      )}
      <div className="types-actions" style={{ display: 'flex', gap: 8, marginBottom: 10, flexWrap: 'wrap' }}>
        {onClassify && <button className="btn-ghost" data-testid="types-auto-classify"
          disabled={!!pendingRemove || editorBusy} onClick={onClassify}>
          <Icon name="sparkles" size={13} /> {t('toolbar.autoClassify')}
        </button>}
        {onOpenMatching && <button className="btn-ghost" disabled={!!pendingRemove || editorBusy}
          onClick={onOpenMatching}>{t('classifying.matchingRules')}</button>}
        <button className="btn-primary" data-testid="type-add-open"
          style={{ padding: '6px 14px', fontSize: 12 }} disabled={!!pendingRemove || writeBlocked || editorBusy}
          onClick={() => setEditor({ mode: 'add' })}>{t('types.add')}</button>
      </div>
      <input className="types-search" type="search" value={query}
        aria-label={t('types.search')} placeholder={t('types.search')}
        onChange={event => setQuery(event.target.value)}
        onKeyDown={event => {
          if (event.key === 'Escape' && query) {
            event.stopPropagation()
            setQuery('')
          }
        }} />
      <div className="rules-list">
        {filter && list.length === 0 && <p className="matching-hint">{t('types.noSearchResults')}</p>}
        {list.map((item,i)=>(<div key={item.id || i} className="rule-item" data-testid={item.id ? `type-row-${item.id}` : undefined}>
          <span className="type-icon" aria-hidden="true"
            style={item.color?{color:item.color,fontSize:16,width:24}:{fontSize:16,width:24}}>{item.icon||'○'}</span>
          <span className="rule-name">{item.name}</span>
          <button type="button" className="icon-btn type-edit"
              aria-label={`${t('types.edit')} ${item.name||''}`} title={t('types.edit')}
              disabled={!!pendingRemove || writeBlocked || editorBusy}
              onClick={()=>setEditor({ mode:'edit', entry:item })}>
              <Icon name="edit" size={13} />
          </button>
          <button type="button" className="icon-btn icon-btn-danger type-remove"
            aria-label={`${t('types.remove')} ${item.name||''}`}
            title={item.builtin ? t('types.builtinUndeletable') : t('types.remove')}
            disabled={item.builtin===true || pendingRemove===item.id || writeBlocked || editorBusy}
            onClick={()=>handleRemove(item)}>
            <Icon name="close" size={13} />
          </button>
        </div>))}
      </div>
      <p style={{fontSize:11,color:'var(--text2)',marginTop:8}}>{t('types.saveHint')}</p>
      {editor && (
        <TypeEditorModal mode={editor.mode} entry={editor.entry}
          onClose={closeEditor} onSubmit={handleSubmit}
          onBusyChange={handleEditorBusy} canWrite={!writeBlocked} blockReason={blockReason} />
      )}
    </Frame>
  )
}
