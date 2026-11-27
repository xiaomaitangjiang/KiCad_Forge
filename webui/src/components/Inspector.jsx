import { useCallback, useEffect, useLayoutEffect, useRef, useState, useSyncExternalStore } from 'react'
import { createPortal } from 'react-dom'
import { useTranslation } from 'react-i18next'
import { PluginTabs } from './PluginSlot'
import { inspectorService } from '../services/inspector'
import { createInspectorModel } from '../models/inspector.js'
import SymbolSettings from './SymbolSettings'
import { SymbolMatchModal } from './Modals'
import { footprintStatusOf, footprintView, modelStatusOf, modelView } from '../lib/footprintStatus'
import { typeColorOf, typeLabelOf, typeMetaOf } from '../lib/typeMetadata'
import { editingRuntime } from '../editing/runtime'
import { shortcutLabel } from '../editing/command-service'
import { useOverlayLayer } from '../workbench/overlay'
import Icon from '../ui/Icon'

const SHORTCUT_ITEMS = [
  { id: 'copy', key: 'topbar.copy' },
  { id: 'cut', key: 'topbar.cut' },
  { id: 'paste', key: 'topbar.paste' },
  { id: 'selectAll', key: 'topbar.selectAll' },
  { id: 'undo', key: 'topbar.undo' },
]

// Fixed-position popover rendered via portal — escapes the .inspector scroll
// container so it is never clipped. Prefers popping above the anchor row.
// kind='footprint' 时候选按服务端状态显示原因：失效/未检查的一律不可选
// （选中了宿主也会拒绝，不能先让用户以为能换）；error 是搜索请求的真实错误。
function SearchPopover({ open, anchorEl, query, results, kind, error, placeholder, onQuery, onSelect, onClose }) {
  const { t } = useTranslation()
  const popRef = useRef(null)
  const inputRef = useRef(null)
  const focusedRef = useRef(false)
  const [pos, setPos] = useState(null)
  // 搜索浮层进同一浮层栈：Escape 只关它；关闭后焦点回到打开它的字段。
  const popInStack = useOverlayLayer(onClose, open)
  useEffect(() => {
    if (!open || popInStack) return undefined
    const onKey = (event) => {
      if (event.key !== 'Escape') return
      event.stopPropagation()
      onClose()
    }
    document.addEventListener('keydown', onKey)
    return () => document.removeEventListener('keydown', onKey)
  }, [open, popInStack, onClose])
  useEffect(() => {
    if (!open) return undefined
    return () => { if (anchorEl?.isConnected) anchorEl.focus?.() }
  }, [open, anchorEl])
  // 首次定位前浮层是 visibility:hidden，autoFocus 在那个阶段拿不到焦点；可见后再聚焦一次。
  useEffect(() => {
    if (!open) { focusedRef.current = false; return }
    if (!pos || focusedRef.current) return
    focusedRef.current = true
    inputRef.current?.focus()
  }, [open, pos])

  const place = useCallback(() => {
    if (!open || !anchorEl) return
    const a = anchorEl.getBoundingClientRect()
    const width = Math.min(360, window.innerWidth - 24)
    // Measure real height (capped) from the DOM if mounted, else estimate
    const h = popRef.current ? popRef.current.offsetHeight : 200
    const above = a.top - 8
    let top, maxH
    if (above >= Math.min(240, h)) {           // enough room above
      top = a.top - h - 8; maxH = a.top - 16
    } else {                                    // pop below
      top = a.bottom + 8; maxH = window.innerHeight - a.bottom - 24
    }
    let left = Math.min(a.left, window.innerWidth - width - 16)
    left = Math.max(8, left)
    setPos({ top, left, width, maxHeight: Math.max(160, Math.min(320, maxH)) })
  }, [open, anchorEl])

  // Re-measure only when the popover's inputs change. Without a dependency
  // array this ran on EVERY render, and place() always setPos()s a fresh
  // object literal → render → effect → setPos → render → … infinite loop
  // (browser freeze / white screen).
  useLayoutEffect(() => { place() }, [place, query, results, error])
  useEffect(() => {
    if (!open || !anchorEl) return
    window.addEventListener('resize', place)
    return () => window.removeEventListener('resize', place)
  }, [open, anchorEl, place])

  if (!open) return null
  return createPortal(
    <div className="search-popover" ref={popRef}
      style={pos ? { top: pos.top, left: pos.left, width: pos.width, maxHeight: pos.maxHeight } : { visibility: 'hidden' }}>
      <div className="search-popover-header">
        <input ref={inputRef} autoFocus value={query} onChange={e => onQuery(e.target.value)}
          placeholder={placeholder} className="search-popover-input" />
        <button type="button" className="search-popover-close"
          aria-label={t('inspector.close')} title={t('inspector.close')}
          onClick={onClose}>
          <Icon name="close" size={13} />
        </button>
      </div>
      <div className="search-popover-list">
        {/* 搜索失败要显示真实错误，不能伪装成「没有候选」 */}
        {error && <div className="search-popover-error" data-testid="search-popover-error">{error}</div>}
        {!error && results.length === 0 && <div className="search-popover-empty">{query.length > 0 ? '—' : '...'}</div>}
        {results.map(r => {
          // 封装候选只在服务端说 available 时可选；缺少状态=未检查，也不是可用
          const state = kind === 'footprint' ? footprintView(r) : null
          const selectable = state === null || state.available
          return (
            <div key={r.id}
              className={`search-popover-item${selectable ? '' : ' disabled'}`}
              data-status={state ? state.status : undefined}
              data-selectable={state ? (selectable ? 'true' : 'false') : undefined}
              onClick={() => selectable && onSelect(r)}>
              <span className="search-popover-name">{r.name}</span>
              {r.pad_count != null && <span className="search-popover-extra">{r.pad_count}p</span>}
              {r.format != null && <span className="search-popover-extra">{r.format}</span>}
              {state && !state.available && (
                <span className={`status-note ${state.tone}`}>
                  {t(state.labelKey)}{state.reasonKey ? `（${t(state.reasonKey)}）` : ''}
                </span>
              )}
            </div>
          )
        })}
      </div>
    </div>,
    document.body)
}

function RelationCard({
  iconName, label, valueText, isEmpty, pillTone, pillText, reasonText,
  locked, onClick, testid, dataStatus, clickTitle, lockedTitle,
}) {
  const interactive = Boolean(onClick)
  return (
    <div
      className={`inspector-relation-card${interactive ? ' is-interactive' : ''}${locked ? ' is-locked' : ''}`}
      data-testid={testid}
      data-status={dataStatus}
      tabIndex={interactive ? 0 : undefined}
      role={interactive ? 'button' : undefined}
      title={locked ? lockedTitle : (reasonText || (interactive ? clickTitle : undefined))}
      onClick={onClick}
      onKeyDown={interactive ? (event) => {
        if (event.key !== 'Enter' && event.key !== ' ') return
        event.preventDefault()
        onClick(event)
      } : undefined}
    >
      <div className="inspector-relation-top">
        <Icon name={iconName} size={13} className="inspector-relation-icon" />
        <span className="inspector-relation-label">{label}</span>
        <span className={`status-pill ${pillTone}`}>
          {pillTone === 'ok' ? <Icon name="check" size={11} /> : null}
          {pillTone === 'warn' || pillTone === 'bad' ? <Icon name="warning" size={11} /> : null}
          <span>{pillText}</span>
        </span>
        {interactive ? (
          <span className="inspector-relation-edit" aria-hidden="true">
            <Icon name="edit" size={12} />
          </span>
        ) : null}
      </div>
      <div className={`inspector-relation-val${isEmpty ? ' is-empty' : ''}`} title={valueText}>
        {valueText}
      </div>
      {reasonText ? (
        <div className={`inspector-relation-reason tone-${pillTone}`} title={reasonText}>
          {reasonText}
        </div>
      ) : null}
    </div>
  )
}

export default function Inspector({
  selected, selectionCount = 0, onClearSelection,
  onDeleteSymbol, onRefresh, toastMsg, typeMap, workspaceId, libraryNames,
}) {
  const { t } = useTranslation()
  const callbacks = useRef({ onRefresh })
  callbacks.current = { onRefresh }
  const [model] = useState(() => createInspectorModel({
    service: inspectorService,
    refresh: () => callbacks.current.onRefresh?.(),
  }))
  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  const [pickerAnchor, setPickerAnchor] = useState(null)
  const [settingsOpen, setSettingsOpen] = useState(false)
  const { picker, query: searchQ } = snapshot
  const bindingRead = snapshot.selected === selected ? snapshot.binding : null
  const binding = bindingRead?.data ?? null
  const bindingError = bindingRead?.error
  const results = snapshot.search.data || []
  const searchError = snapshot.search.error
    ? snapshot.search.error.message || t('toast.failedUnknown') : ''
  const symMatches = snapshot.matchesOpen && snapshot.matches.status !== 'loading'
    ? snapshot.matches.data || [] : null

  useLayoutEffect(() => {
    model.select(selected)
    setPickerAnchor(null)
    // Clear resources, rather than terminally dispose the model: React's
    // StrictMode repeats setup after cleanup on this same component instance.
    return () => { model.select(null) }
  }, [model, selected])

  function notify(message) {
    if (toastMsg) toastMsg(message)
    else alert(message)
  }
  function showOutcome(outcome) {
    if (outcome.status === 'missing-footprint') notify(t('inspector.noFootprintFirst'))
    else if (outcome.status === 'failed' || outcome.status === 'refresh-failed') {
      notify(t('toast.failed', { error: outcome.error?.message || t('toast.failedUnknown') }))
    }
    return outcome
  }

  // 多选（ED-023）：集合态只给只读摘要与清除入口；单对象写操作必须指向
  // 明确的活动对象，不能把“最近点击的对象”当成批量目标。
  if (selectionCount > 1 || (selectionCount > 0 && !selected)) return (
    <div className="inspector">
      <div className="inspector-multi" data-testid="inspector-multi">
        <h4>{t('inspector.multiTitle', { count: selectionCount })}</h4>
        <p>{t('inspector.multiHint')}</p>
        {onClearSelection ? (
          <button type="button" className="btn" onClick={onClearSelection}>{t('app.clearSelection')}</button>
        ) : null}
        {/* 多选时插件仍应拿到兼容的活动对象，而不是整块区域消失（plan §3） */}
        {selected ? (
          <PluginTabs slot="inspector.tab" ownerProps={{ workspaceId: workspaceId || null, symbolId: selected.id, binding: null, typeMap }} defaultLabel={t('inspector.defaultTab')}>
            <div className="inspector-section">
              <div className="inspector-kv">
                <span className="inspector-kv-key">{t('inspector.multiActive')}</span>
                <span className="inspector-kv-val">{selected.name}</span>
              </div>
            </div>
          </PluginTabs>
        ) : null}
      </div>
    </div>
  )

  if (!selected) {
    const platform = editingRuntime.platform()
    return (
      <div className="inspector">
        <div className="inspector-empty inspector-empty-guide" data-testid="inspector-empty">
          <div className="inspector-empty-block">
            <strong className="inspector-empty-title">{t('inspector.emptyTitle')}</strong>
            <p className="inspector-empty-desc">{t('inspector.emptySelectionHint')}</p>
          </div>

          <div className="inspector-empty-block">
            <h5>{t('inspector.statusLegend')}</h5>
            <div className="inspector-legend">
              <span className="symbol-status ok" aria-hidden="true" />
              <span>{t('symbolStatus.legendOk')}</span>
              <span className="symbol-status warn" aria-hidden="true" />
              <span>{t('symbolStatus.legendWarn')}</span>
              <span className="symbol-status bad" aria-hidden="true" />
              <span>{t('symbolStatus.legendBad')}</span>
            </div>
          </div>

          <div className="inspector-empty-block">
            <h5>{t('inspector.shortcutsTitle')}</h5>
            <div className="inspector-shortcuts">
              {SHORTCUT_ITEMS.map((item) => (
                <div key={item.id} className="inspector-shortcut-row">
                  <span>{t(item.key)}</span>
                  <kbd className="kf-kbd">{shortcutLabel(item.id, platform)}</kbd>
                </div>
              ))}
            </div>
          </div>
        </div>
      </div>
    )
  }

  function closePicker() {
    model.closePicker()
    setPickerAnchor(null)
  }
  function openPicker(kind, event) {
    setPickerAnchor(event?.currentTarget || null)
    model.openPicker(kind)
  }
  function onQuery(query) { model.search(query) }
  async function onSelect(item) { showOutcome(await model.selectCandidate(item)) }
  async function onSettingsChanged() { showOutcome(await model.refresh()) }
  async function findMatches() { showOutcome(await model.findMatches()) }
  async function pickMatch(item) { showOutcome(await model.pickMatch(item)) }

  // 身份是 type_id（旧响应才回退到 type），展示名/图标/颜色取自同一份类型配置：
  // 改名不改 ID，重排与改图标都不影响已落库的数据；认不出的历史 ID 原样显示。
  const typeId = selected.type_id || selected.type
  const configuredIcon = typeMetaOf(typeMap, typeId)?.icon || ''
  const typeColor = typeColorOf(typeMap, typeId)
  const rawTypeLabel = typeLabelOf(typeMap, typeId, selected.type)
  const isUnclassified = !typeId || typeId === 'Unknown'
  const typeLabel = isUnclassified
    ? (rawTypeLabel && rawTypeLabel !== 'Unknown' ? rawTypeLabel : t('app.typeUnknown'))
    : (rawTypeLabel || t('app.typeUnknown'))
  const sourceLibName = libraryNames?.[selected.library_id] || selected.library_id || ''

  const locked = !!selected.locked
  // 分页已检查过的关联可立即展示，绑定读取完成后使用（或报告）最新结果。
  const bindingFailed = bindingRead?.status === 'error'
  const bindingErrorText = bindingError?.message || ''
  const bindingLoading = !bindingFailed && bindingRead?.status !== 'ready'
  const statusSource = binding ?? selected
  const summaryFootprint = footprintStatusOf(selected)
  const useSummary = binding === null && summaryFootprint !== 'unknown'
  const useSummaryModel = useSummary &&
    (summaryFootprint !== 'available' || modelStatusOf(selected) !== 'unknown')
  const fpState = footprintView(statusSource, { loading: bindingLoading && !useSummary, failed: bindingFailed })
  const modelState = modelView(statusSource, { loading: bindingLoading && !useSummaryModel, failed: bindingFailed })

  const stateBadgeText = (state, isOk) => {
    if (isOk) return t('inspector.statusOkShort')
    if (state.loading) return t('footprintStatus.loading')
    if (state.failed) return t('footprintStatus.error')
    return t(state.labelKey)
  }
  const stateReasonText = (state, isOk) => {
    if (isOk || state.loading) return ''
    if (state.failed) {
      return bindingErrorText
        ? t('footprintStatus.errorWithReason', { error: bindingErrorText })
        : t('footprintStatus.error')
    }
    return state.reasonKey ? t(state.reasonKey) : ''
  }

  const fpValue = fpState.available
    ? (statusSource.footprint_name || fpState.reference || t('inspector.notAssigned'))
    : (fpState.reference || t('inspector.notAssigned'))
  const fpIsEmpty = !fpState.available && !fpState.reference
  const fpPillTone = fpState.available ? 'ok' : (fpState.loading || fpState.failed ? 'unknown' : fpState.tone)
  const fpPillText = stateBadgeText(fpState, fpState.available)
  const fpReason = stateReasonText(fpState, fpState.available)

  const modelValue = statusSource.model_name || t('inspector.notLinked')
  const modelIsEmpty = !statusSource.model_name
  const modelPillTone = modelState.usable ? 'ok' : (modelState.status === 'loading' || modelState.status === 'error' ? 'unknown' : modelState.tone)
  const modelPillText = stateBadgeText(modelState, modelState.usable)
  const modelReason = stateReasonText(modelState, modelState.usable)

  const showFindMatches = !bindingLoading && !fpState.reference
  const showReplaceFootprint = !locked && fpState.canReplace
  const showQuickActions = showFindMatches || showReplaceFootprint

  return (
    <div className="inspector">
      <div className="inspector-header">
        <div className="inspector-icon" aria-hidden="true"
          data-placeholder={configuredIcon ? undefined : 'true'}
          style={typeColor ? { color: typeColor } : undefined}>
          {configuredIcon || <Icon name="chip" size={20} />}
        </div>
        <div className="inspector-header-title">
          <h4 title={selected.name}>{selected.name}</h4>
          <div className="inspector-type" data-testid="inspector-type">
            {typeColor ? <span className="type-swatch" style={{ background: typeColor }} aria-hidden="true" /> : null}
            {typeLabel}
          </div>
          {sourceLibName ? (
            <div className="inspector-source-line" title={sourceLibName}>{sourceLibName}</div>
          ) : null}
        </div>
        <button type="button" className="inspector-gear" onClick={() => setSettingsOpen(true)} disabled={locked}
          aria-label={t('inspector.settings')} title={locked ? t('inspector.lockedHint') : t('inspector.settings')}>
          <Icon name="gear" size={15} />
        </button>
      </div>
      {locked && (
        <div className="inspector-locked" role="note">
          <Icon name="lock" size={13} className="inspector-locked-icon" />
          <span>{t('inspector.lockedHint')}</span>
        </div>
      )}
      <PluginTabs slot="inspector.tab" ownerProps={{ workspaceId: workspaceId || null, symbolId: selected.id, binding, typeMap }} defaultLabel={t('inspector.defaultTab')}>
        <div className="inspector-section">
          <h5>{t('inspector.relations')}</h5>
          <div className="inspector-relations">
            <RelationCard
              iconName="footprint"
              label={t('inspector.footprint')}
              valueText={fpValue}
              isEmpty={fpIsEmpty}
              pillTone={fpPillTone}
              pillText={fpPillText}
              reasonText={fpReason}
              locked={locked}
              onClick={locked ? undefined : (ev) => openPicker('footprint', ev)}
              testid={`fp-state-${fpState.status}`}
              dataStatus={fpState.status}
              clickTitle={t('inspector.clickToChange')}
              lockedTitle={t('inspector.lockedHint')}
            />
            <RelationCard
              iconName="cube"
              label={t('inspector.3dModel')}
              valueText={modelValue}
              isEmpty={modelIsEmpty}
              pillTone={modelPillTone}
              pillText={modelPillText}
              reasonText={modelReason}
              locked={locked}
              onClick={locked ? undefined : (ev) => openPicker('model', ev)}
              testid={`model-state-${modelState.status}`}
              dataStatus={modelState.status}
              clickTitle={t('inspector.clickToChange')}
              lockedTitle={t('inspector.lockedHint')}
            />
          </div>
        </div>

        <div className="inspector-section">
          <h5>{t('inspector.attributes')}</h5>
          <dl className="inspector-kv">
            <dt className="inspector-kv-key">{t('inspector.pinCount')}</dt>
            <dd className="inspector-kv-val">{selected.pins || '—'}</dd>
            <dt className="inspector-kv-key">{t('inspector.mpn')}</dt>
            <dd className="inspector-kv-val is-mono" title={selected.mpn || ''}>{selected.mpn || '—'}</dd>
            <dt className="inspector-kv-key">{t('inspector.value')}</dt>
            <dd className="inspector-kv-val is-mono" title={selected.value || ''}>{selected.value || '—'}</dd>
            {sourceLibName ? (
              <>
                <dt className="inspector-kv-key">{t('inspector.source')}</dt>
                <dd className="inspector-kv-val is-mono" title={sourceLibName}>{sourceLibName}</dd>
              </>
            ) : null}
          </dl>
        </div>

        <SearchPopover
          open={!!picker}
          anchorEl={pickerAnchor}
          query={searchQ}
          results={results}
          kind={picker}
          error={searchError}
          placeholder={picker === 'footprint' ? t('inspector.searchFootprint') : t('inspector.searchModel')}
          onQuery={onQuery}
          onSelect={onSelect}
          onClose={closePicker}
        />

        {showQuickActions && (
          <div className="inspector-section">
            <h5>{t('inspector.quickActions')}</h5>
            <div className="actions">
              {showReplaceFootprint && (
                <button type="button" data-testid="inspector-replace-footprint"
                  onClick={(ev) => openPicker('footprint', ev)}>
                  <Icon name="swap" size={14} />
                  <span>{t('inspector.replaceFootprint')}</span>
                </button>
              )}
              {showFindMatches && (
                <button type="button" onClick={findMatches}>
                  <Icon name="search" size={14} />
                  <span>{t('inspector.findFootprint')}</span>
                </button>
              )}
            </div>
          </div>
        )}

        <div className="inspector-danger-zone">
          <h5>{t('inspector.dangerZone')}</h5>
          <button type="button" className="btn-danger-ghost"
            onClick={() => onDeleteSymbol(selected)}
            disabled={locked}
            title={locked ? t('inspector.lockedHint') : undefined}>
            <Icon name="trash" size={14} />
            <span>{t('inspector.deleteSymbol')}</span>
          </button>
        </div>
      </PluginTabs>

      {/* 加载中/请求失败（含真实原因）必须一起传进去：
          设置弹窗不能拿列表里的旧 available 快照当结论，也不能丢掉失败原因 */}
      <SymbolSettings open={settingsOpen} symbol={selected} binding={binding}
        bindingLoading={bindingLoading} bindingError={bindingError}
        onClose={() => setSettingsOpen(false)} onChanged={onSettingsChanged} toastMsg={toastMsg} />

      {symMatches !== null && (
        <SymbolMatchModal symbol={selected} matches={symMatches}
          onClose={model.closeMatches} onPick={pickMatch} />
      )}
    </div>
  )
}
