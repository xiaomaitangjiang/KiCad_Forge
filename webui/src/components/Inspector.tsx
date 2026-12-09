import { createPortal } from 'react-dom'
import { Modal } from './Dialog.tsx'
import type { SymbolRow } from '../models/symbol-response.ts'
import type { Candidate, Match } from '../models/binding-response.ts'
import type { TypeMap } from '../lib/typeMetadata.ts'
import { useEffect, useLayoutEffect, useRef, useState, useSyncExternalStore } from 'react'
import { useTranslation } from 'react-i18next'
import { PluginTabs } from './PluginSlot.tsx'
import { inspectorService } from '../services/inspector.ts'
import { loadGraphicPreview } from '../services/graphicPreview.ts'
import { createInspectorModel } from '../models/inspector.ts'
import SymbolSettings from './SymbolSettings.tsx'
import { SymbolMatchModal } from './Modals.ts'
import { footprintStatusOf, footprintView, modelStatusOf, modelView } from '../lib/footprintStatus.ts'
import { typeColorOf, typeLabelOf, typeMetaOf } from '../lib/typeMetadata.ts'
import Icon from '../ui/Icon.tsx'

import SearchPopover from './inspector/SearchPopover.tsx'
import RelationCard from './inspector/RelationCard.tsx'
import InspectorEmptyGuide from './inspector/InspectorEmptyGuide.tsx'

type Picker = 'footprint' | 'model'
type PickerEvent = React.MouseEvent<HTMLElement> | React.KeyboardEvent<HTMLElement>
type DisplayState = { labelKey: string; reasonKey: string; loading?: boolean; failed?: boolean }
interface InspectorProps {
  selected: SymbolRow | null
  selectionCount?: number
  onClearSelection?(): void
  onDeleteSymbol?(symbol: SymbolRow): void
  onRefresh?(): unknown
  toastMsg?(message: string): void
  typeMap?: TypeMap
  workspaceId?: string
  libraryNames?: Record<string, string>
}
function GraphicPreview({ src, title, error }: { src: string; title: string; error: string }) {
  const { t } = useTranslation()
  const [failure, setFailure] = useState<string | null>(null)
  const [image, setImage] = useState('')
  const [attempt, setAttempt] = useState(0)
  const [expanded, setExpanded] = useState(false)
  const trigger = useRef<HTMLButtonElement>(null)
  const expandLabel = t('inspector.expandPreview', { title })
  useEffect(() => {
    const controller = new AbortController()
    let url = ''
    setImage('')
    setFailure(null)
    loadGraphicPreview(src, controller.signal).then(blob => {
      if (controller.signal.aborted) return
      url = URL.createObjectURL(blob)
      setImage(url)
    }).catch((cause: unknown) => {
      if (!controller.signal.aborted) setFailure(cause instanceof Error ? cause.message : '')
    })
    return () => {
      controller.abort()
      if (url) URL.revokeObjectURL(url)
    }
  }, [src, attempt])
  const onImageError = () => { setExpanded(false); setFailure('') }
  return (
    <figure className="inspector-graphic">
      <figcaption>{title}</figcaption>
      {failure !== null ? (
        <div className="inspector-graphic-error" role="status">
          {error} {failure}
          <button type="button" onClick={() => setAttempt(value => value + 1)}>{t('inspector.retryPreview')}</button>
        </div>
      ) : (
        <button type="button" ref={trigger} disabled={!image} aria-busy={!image} className="inspector-graphic-trigger"
          aria-label={expandLabel} title={expandLabel} aria-haspopup="dialog" onClick={() => setExpanded(true)}>
          {image && <img src={image} alt={title} onError={onImageError} />}
        </button>
      )}
      {expanded && createPortal(
        <Modal title={title} className="inspector-graphic-dialog" onClose={() => setExpanded(false)}>
          {image && <img src={image} alt={title} onError={onImageError} />}
        </Modal>, trigger.current?.closest('.app') ?? document.body)}
    </figure>
  )
}

export default function Inspector({
  selected, selectionCount = 0, onClearSelection,
  onDeleteSymbol, onRefresh, toastMsg, typeMap, workspaceId, libraryNames,
}: InspectorProps) {
  const { t } = useTranslation()
  const callbacks = useRef({ onRefresh })
  callbacks.current = { onRefresh }
  const [model] = useState(() => createInspectorModel({
    service: inspectorService,
    refresh: () => callbacks.current.onRefresh?.(),
  }))
  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  const [pickerAnchor, setPickerAnchor] = useState<HTMLElement | null>(null)
  const [settingsOpen, setSettingsOpen] = useState(false)
  const { picker, query: searchQ } = snapshot
  const bindingRead = snapshot.selected === selected ? snapshot.binding : null
  const binding = bindingRead?.data ?? null
  const bindingError = bindingRead?.error
  const results = snapshot.search.data || []
  const searchError = snapshot.search.error
    ? snapshot.search.error instanceof Error ? snapshot.search.error.message : t('toast.failedUnknown') : ''
  const symMatches = snapshot.matchesOpen && snapshot.matches.status !== 'loading'
    ? snapshot.matches.data || [] : null

  useLayoutEffect(() => {
    model.select(selected)
    setPickerAnchor(null)
    // Clear resources, rather than terminally dispose the model: React's
    // StrictMode repeats setup after cleanup on this same component instance.
    return () => { model.select(null) }
  }, [model, selected])

  function notify(message: string) {
    if (toastMsg) toastMsg(message)
    else alert(message)
  }
  function showOutcome(outcome: { status: string; error?: unknown }) {
    if (outcome.status === 'missing-footprint') notify(t('inspector.noFootprintFirst'))
    else if (outcome.status === 'failed' || outcome.status === 'refresh-failed') {
      notify(t('toast.failed', { error: outcome.error instanceof Error ? outcome.error.message : t('toast.failedUnknown') }))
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

  if (!selected) return <InspectorEmptyGuide />

  function closePicker() {
    model.closePicker()
    setPickerAnchor(null)
  }
  function openPicker(kind: Picker, event: PickerEvent) {
    setPickerAnchor(event?.currentTarget || null)
    model.openPicker(kind)
  }
  function onQuery(query: string) { model.search(query) }
  async function onSelect(item: Candidate) { showOutcome(await model.selectCandidate(item)) }
  async function onSettingsChanged() { showOutcome(await model.refresh()) }
  async function findMatches() { showOutcome(await model.findMatches()) }
  async function pickMatch(item: Match) { showOutcome(await model.pickMatch(item)) }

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
  const sourceLibName = libraryNames?.[selected.library_id || ''] || selected.library_id || ''

  const locked = !!selected.locked
  // 分页已检查过的关联可立即展示，绑定读取完成后使用（或报告）最新结果。
  const bindingFailed = bindingRead?.status === 'error'
  const bindingErrorText = bindingError instanceof Error ? bindingError.message : ''
  const bindingLoading = !bindingFailed && bindingRead?.status !== 'ready'
  const statusSource = binding ?? selected
  const summaryFootprint = footprintStatusOf(selected)
  const useSummary = binding === null && summaryFootprint !== 'unknown'
  const useSummaryModel = useSummary &&
    (summaryFootprint !== 'available' || modelStatusOf(selected) !== 'unknown')
  const fpState = footprintView(statusSource, { loading: bindingLoading && !useSummary, failed: bindingFailed })
  const modelState = modelView(statusSource, { loading: bindingLoading && !useSummaryModel, failed: bindingFailed })

  const stateBadgeText = (state: DisplayState, isOk: boolean) => {
    if (isOk) return t('inspector.statusOkShort')
    if (state.loading) return t('footprintStatus.loading')
    if (state.failed) return t('footprintStatus.error')
    return t(state.labelKey)
  }
  const stateReasonText = (state: DisplayState, isOk: boolean) => {
    if (isOk || state.loading) return ''
    if (state.failed) {
      return bindingErrorText
        ? t('footprintStatus.errorWithReason', { error: bindingErrorText })
        : t('footprintStatus.error')
    }
    return state.reasonKey ? t(state.reasonKey) : ''
  }

  const exempt = selected.footprint_exempt === true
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

  const showFindMatches = !exempt && !bindingLoading && !fpState.reference
  const showReplaceFootprint = !exempt && !locked && fpState.canReplace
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
        <div className="inspector-section inspector-graphics">
          <GraphicPreview key={'symbol-' + selected.id}
            src={`/api/symbols/${encodeURIComponent(selected.id)}/graphics?format=svg`}
            title={t('inspector.symbolPreview')} error={t('inspector.symbolPreviewError')} />
          {fpState.available && statusSource.footprint_id && (
            <GraphicPreview key={'footprint-' + statusSource.footprint_id}
              src={`/api/footprints/${encodeURIComponent(statusSource.footprint_id)}/graphics?format=svg`}
              title={t('inspector.footprintPreview')} error={t('inspector.footprintPreviewError')} />
          )}
        </div>
        <div className="inspector-section">
          <h5>{t('inspector.relations')}</h5>
          {exempt && !fpState.reference ? (
            <div className="inspector-exempt-note" data-testid="inspector-exempt-note">
              {t('inspector.footprintExemptHint')}
            </div>
          ) : (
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
          )}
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
            onClick={() => onDeleteSymbol?.(selected)}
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
        onClose={() => setSettingsOpen(false)} onChanged={onSettingsChanged} toastMsg={notify} />

      {symMatches !== null && (
        <SymbolMatchModal symbol={selected} matches={symMatches}
          onClose={model.closeMatches} onPick={pickMatch} />
      )}
    </div>
  )
}
