import { useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { footprintView, modelIsUsable } from '../lib/footprintStatus'
import { typeColorOf, typeLabelOf } from '../lib/typeMetadata'
import { editingRuntime } from '../editing/runtime'
import { reasonLabel } from '../editing/reasons'
import { isSelected } from '../editing/selection-model'
import { shortcutLabel } from '../editing/command-service'
import { PluginEntries, PluginSlot, usePluginEntries } from './PluginSlot'
import { useOverlayLayer } from '../workbench/overlay'
import Icon from '../ui/Icon'
import {
  ROW_HEIGHT_COMPACT, ROW_HEIGHT_DEFAULT, VIRTUAL_OVERSCAN, VIRTUAL_ROW_THRESHOLD, useVirtualRows,
} from './useVirtualRows'

const EDIT_ITEMS = [
  { id: 'copy', label: 'copy' },
  { id: 'cut', label: 'cut' },
  { id: 'paste', label: 'paste' },
  { id: 'selectAll', label: 'selectAll' },
  { id: 'undo', label: 'undo', history: 'undoLabel' },
  { id: 'redo', label: 'redo', history: 'redoLabel' },
]

const SKELETON_ROWS = [0, 1, 2, 3, 4, 5]

function escapeAttrValue(value) {
  const str = String(value)
  if (typeof CSS !== 'undefined' && typeof CSS.escape === 'function') return CSS.escape(str)
  return str.replace(/["\\]/g, '\\$&')
}

// Vertical aligned row list — one row per component (status / name / footprint / type [/ plugin relation]).
// 圆点与问题筛选只看服务端状态：旧的 has_footprint/has_3d_model 不能把
// 失效封装显示成正常。
// 多选（ED-020..024）：集合按 UUID 维护；单击替换、Ctrl/Cmd 切换、Shift 按
// 当前排序连续选择；右键菜单与顶栏共用同一命令服务与可用状态。
export default function SymbolTable({
  symbols = [], pagination, selection, onSelect, onClearSelection, filter, issueFilter,
  hasLibraryFilter = false, search = '', compact = false,
  typeMap, workspaceId, libraryNames, pendingCutIds, loading, error, onRetry, onCommandResult,
  onOpenSettings, onClearFilters, onClearSearch, scrollRequest = null,
}) {
  const { t } = useTranslation()
  const [menu, setMenu] = useState(null)
  const [, setBarTick] = useState(0)
  const menuRef = useRef(null)
  const contentRef = useRef(null)
  const pendingFocusIndexRef = useRef(null)
  const lastScrollRequest = useRef(null)
  const menuEntries = usePluginEntries('contextmenu.item')
  const accessoryEntries = usePluginEntries('card.accessory')
  const showAccessory = accessoryEntries.length > 0

  // 结果顺序由 App 提供（当前搜索/筛选/工作空间/排序），这里不再二次过滤，
  // 否则 Shift 连续选择与全选会和状态栏计数不一致。
  const filtered = symbols
  const total = pagination?.total ?? filtered.length
  const rowAt = pagination?.rowAt || ((index) => filtered[index])
  const loadWindow = pagination?.loadWindow
  const snapshotEpoch = pagination?.snapshotEpoch
  const queryKey = pagination?.key
  const rowHeight = compact ? ROW_HEIGHT_COMPACT : ROW_HEIGHT_DEFAULT

  const {
    virtualized, startIndex, endIndex, topSpacer, totalHeight, scrollToIndex,
  } = useVirtualRows({
    containerRef: contentRef,
    totalCount: total,
    rowHeight,
    overscan: VIRTUAL_OVERSCAN,
    threshold: VIRTUAL_ROW_THRESHOLD,
    stickyHeaderHeight: 32,
  })

  useOverlayLayer(() => setMenu(null), Boolean(menu))

  useEffect(() => {
    if (!menu) return undefined
    const closeOnOutside = (event) => {
      if (menuRef.current && event.target instanceof Node && menuRef.current.contains(event.target)) return
      setMenu(null)
    }
    const closeOnScroll = () => setMenu(null)
    document.addEventListener('pointerdown', closeOnOutside, true)
    window.addEventListener('scroll', closeOnScroll, true)
    return () => {
      document.removeEventListener('pointerdown', closeOnOutside, true)
      window.removeEventListener('scroll', closeOnScroll, true)
    }
  }, [menu])

  useEffect(() => {
    pendingFocusIndexRef.current = null
    if (contentRef.current) contentRef.current.scrollTop = 0
  }, [queryKey])

  useEffect(() => {
    if (loadWindow) void loadWindow(startIndex, endIndex, selection?.activeId)
  }, [loadWindow, snapshotEpoch, startIndex, endIndex, selection?.activeId, loading])

  // 键盘索引导航到未加载行时，先滚动和补页，渲染后再落焦。
  useEffect(() => {
    const index = pendingFocusIndexRef.current
    const targetId = index === null ? null : rowAt(index)?.id
    if (!targetId || !contentRef.current) return
    const node = contentRef.current.querySelector(`[data-symbol-id="${escapeAttrValue(targetId)}"]`)
    if (node) {
      pendingFocusIndexRef.current = null
      node.focus({ preventScroll: true })
    }
  }, [startIndex, endIndex, filtered, rowAt])

  // 外部定位请求（如提交后刷新定位到新建/移动符号）：按 UUID 找索引并滚动到可视区。
  useEffect(() => {
    const targetId = scrollRequest?.id
    if (!targetId || lastScrollRequest.current === scrollRequest) return
    const index = scrollRequest.index ?? filtered.findIndex(item => item.id === targetId)
    if (index >= 0) {
      lastScrollRequest.current = scrollRequest
      scrollToIndex(index, { align: 'center' })
    }
  }, [scrollRequest, filtered, scrollToIndex])

  function selectFromEvent(event, symbol, index) {
    const mode = event.shiftKey ? 'range' : ((event.ctrlKey || event.metaKey) ? 'toggle' : 'single')
    onSelect?.(symbol, { mode, index })
  }

  function focusIndex(nextIndex) {
    if (total === 0) return
    const clamped = Math.max(0, Math.min(total - 1, nextIndex))
    const target = rowAt(clamped)
    pendingFocusIndexRef.current = clamped
    scrollToIndex(clamped, { align: 'auto' })
    if (!target) return
    const existing = contentRef.current?.querySelector(`[data-symbol-id="${escapeAttrValue(target.id)}"]`)
    if (existing) {
      pendingFocusIndexRef.current = null
      existing.focus({ preventScroll: true })
    }
  }

  function handleRowKeyDown(event, symbol, index) {
    if (event.key === 'Enter' || event.key === ' ') {
      event.preventDefault()
      selectFromEvent(event, symbol, index)
      return
    }
    const pageStep = Math.max(1, Math.floor((contentRef.current?.clientHeight || 400) / rowHeight) - 1)
    if (event.key === 'ArrowDown') { event.preventDefault(); focusIndex(index + 1) }
    else if (event.key === 'ArrowUp') { event.preventDefault(); focusIndex(index - 1) }
    else if (event.key === 'Home') { event.preventDefault(); focusIndex(0) }
    else if (event.key === 'End') { event.preventDefault(); focusIndex(total - 1) }
    else if (event.key === 'PageDown') { event.preventDefault(); focusIndex(index + pageStep) }
    else if (event.key === 'PageUp') { event.preventDefault(); focusIndex(index - pageStep) }
  }

  function menuPosition(event) {
    const width = 224
    const height = 278
    return {
      x: Math.max(8, Math.min(event.clientX, (window.innerWidth || 1024) - width - 8)),
      y: Math.max(8, Math.min(event.clientY, (window.innerHeight || 768) - height - 8)),
    }
  }

  function openContextMenu(event, symbol, index) {
    event.preventDefault()
    // 右键已选中的卡片保留现有多选；右键未选中的卡片先单选出它，避免命令
    // 作用在看不见的目标上。菜单打开前冻结快照（ED-002）。
    if (!isSelected(selection, symbol.id)) onSelect?.(symbol, { mode: 'single', index })
    const frozen = editingRuntime.freeze('objects')
    setMenu({ ...menuPosition(event), frozen, symbol })
  }

  // 列表空白区域右键：WebView2 会弹原生浏览器菜单，这里改为打开同一套软件
  // 菜单（ED-002 冻结）。不改变现有选择，也没有具体符号目标 —— 插件插槽只在
  // 卡片菜单渲染（插件入口需要 target symbol）。
  function openBlankContextMenu(event) {
    const target = event.target instanceof Element ? event.target : null
    if (target?.closest('.symbol-card')) return      // 卡片菜单由卡片处理器负责
    if (target?.closest('.context-menu')) return     // 菜单内部右键保持菜单不动
    event.preventDefault()
    const frozen = editingRuntime.freeze('objects')
    setMenu({ ...menuPosition(event), frozen, symbol: null })
  }

  function runMenuCommand(commandId) {
    const frozen = menu?.frozen
    setMenu(null)
    if (!frozen) return
    editingRuntime.execute(commandId, frozen).then((result) => onCommandResult?.(result))
  }

  function itemState(commandId) {
    return menu?.frozen ? editingRuntime.getState(commandId, menu.frozen) : { disabled: true }
  }

  function itemLabel(item) {
    if (item.history) {
      const action = menu?.frozen?.objects?.history?.[item.history]
      if (action) return t(item.id === 'undo' ? 'topbar.undoWith' : 'topbar.redoWith', { action })
    }
    return t(`topbar.${item.label}`)
  }

  function itemTitle(item) {
    const state = itemState(item.id)
    return state.disabled ? (reasonLabel(state.reason, t) || '') : ''
  }

  // 选择条和右键菜单共用同一套 command service 状态：按钮不可用时必须有原因，
  // 而不是只把按钮灰掉。barTick 只用来在异步命令返回后重新取一次状态。
  const barFrozen = selection?.ids?.length ? editingRuntime.freeze('objects') : null
  const barStates = barFrozen ? editingRuntime.getStates(barFrozen) : null

  function runBarCommand(commandId) {
    if (!barFrozen) return
    editingRuntime.execute(commandId, barFrozen).then((result) => {
      onCommandResult?.(result)
      setBarTick(value => value + 1)
    })
  }

  const listClasses = `symbol-list${showAccessory ? '' : ' no-accessory'}${compact ? ' density-compact' : ''}`
  const renderSkeleton = (key) => (
    <div key={key} className="symbol-card skeleton-row" aria-hidden="true">
      <span className="skeleton-dot" />
      <div className="symbol-main">
        <span className="skeleton-bar skeleton-bar-name" />
        {!compact && <span className="skeleton-bar skeleton-bar-sub" />}
      </div>
      <span className="symbol-fp-cell"><span className="skeleton-bar skeleton-bar-fp" /></span>
      <span className="skeleton-bar skeleton-bar-type" />
      {showAccessory ? <span className="symbol-accessory" /> : null}
    </div>
  )

  if (error && total === 0) {
    return (
      <div className="symbol-table-shell" data-editing-domain="symbols">
        <div className="content">
          <div className="empty-state">
            <p className="empty-state-title">{t('app.loadFailed')}</p>
            <p className="empty-state-hint">{error.message || String(error)}</p>
            {onRetry ? (
              <div className="empty-state-actions">
                <button type="button" className="btn" onClick={onRetry}>{t('app.retryLoad')}</button>
              </div>
            ) : null}
          </div>
        </div>
      </div>
    )
  }

  if (loading && total === 0) {
    return (
      <div className="symbol-table-shell" data-editing-domain="symbols">
        <div className="content">
          <div className={listClasses} role="status" aria-label={t('app.loadingSymbols')}>
            <div className="symbol-list-head">
              <span title={t('symbolStatus.legendTooltip')}>
                <span className="symbol-status-head-dot" aria-hidden="true" />
              </span>
              <span>{t('app.columnName')}</span>
              <span className="symbol-col-fp">{t('app.columnFootprint')}</span>
              <span className="symbol-col-type">{t('app.columnType')}</span>
              {showAccessory ? <span>{t('app.columnRelation')}</span> : null}
            </div>
            {SKELETON_ROWS.map(renderSkeleton)}
          </div>
        </div>
      </div>
    )
  }

  if (total === 0) {
    const hasFilters = Boolean(filter || issueFilter || hasLibraryFilter)
    const hasSearch = Boolean(search && search.trim())
    const isFilteredEmpty = hasFilters || hasSearch
    const heading = issueFilter
      ? t('toast.noIssues')
      : (isFilteredEmpty ? t('app.noFilterMatch') : t('app.noSymbols'))
    const hint = issueFilter
      ? ''
      : (isFilteredEmpty ? t('app.noFilterMatchHint') : t('app.noSymbolsHint'))
    return (
      <div className="symbol-table-shell" data-editing-domain="symbols">
        <div className="content">
          <div className="empty-state">
            <div className="icon"><Icon name="issue" size={36} strokeWidth={1.25} /></div>
            <p className="empty-state-title">{heading}</p>
            {hint ? <p className="empty-state-hint">{hint}</p> : null}
            <div className="empty-state-actions">
              {!isFilteredEmpty && onOpenSettings ? (
                <button type="button" className="btn-primary empty-state-btn" onClick={onOpenSettings}>
                  {t('app.openSettings')}
                </button>
              ) : null}
              {hasFilters && onClearFilters ? (
                <button type="button" className="btn empty-state-btn" onClick={onClearFilters}>
                  {t('toolbar.clearAllFilters')}
                </button>
              ) : null}
              {hasSearch && onClearSearch ? (
                <button type="button" className="btn empty-state-btn" onClick={onClearSearch}>
                  {t('toolbar.clearSearch')}
                </button>
              ) : null}
            </div>
          </div>
        </div>
      </div>
    )
  }

  const visibleSlice = pagination
    ? Array.from({ length: endIndex - startIndex }, (_, offset) => rowAt(startIndex + offset))
    : (virtualized ? filtered.slice(startIndex, endIndex) : filtered)
  const baseIndex = virtualized ? startIndex : 0

  const renderRow = (s, offset) => {
    const index = baseIndex + offset
    if (!s) return renderSkeleton(`loading-${index}`)
    const fp = footprintView(s)
    const hasModel = modelIsUsable(s)
    const status = !fp.available
      ? { cls: fp.tone === 'ok' ? 'warn' : fp.tone, key: fp.labelKey }
      : hasModel
        ? { cls: 'ok', key: 'symbolStatus.ok' }
        : { cls: 'warn', key: 'symbolStatus.noModel' }
    const reason = fp.reasonKey ? ` (${t(fp.reasonKey)})` : ''
    const selected = isSelected(selection, s.id)
    const active = selection?.activeId === s.id
    // ED-020：selected 是集合，active 是当前对象；集合里的非活动项用
    // multi-selected，避免把“最近点击”误当成批量目标。
    const pendingCut = pendingCutIds?.has?.(s.id) === true
    const stateClass = (selected ? (active ? ' selected active' : ' selected multi-selected') : '') +
      (pendingCut ? ' pending-cut' : '')

    const rawTypeId = s.type_id || s.type || ''
    const isUnclassified = !rawTypeId || rawTypeId === 'Unknown'
    const resolvedLabel = typeLabelOf(typeMap, rawTypeId, s.type)
    const typeText = isUnclassified
      ? (resolvedLabel && resolvedLabel !== 'Unknown' ? resolvedLabel : t('app.typeUnknown'))
      : resolvedLabel
    const typeColor = isUnclassified ? '' : typeColorOf(typeMap, rawTypeId)
    const fpRef = fp.reference || ''
    const fpClass = `symbol-fp-cell${!fpRef ? ' is-empty' : (fp.tone === 'bad' ? ' is-bad' : '')}`

    return (
      <div key={s.id} className={`symbol-card${stateClass}`}
        role="button" tabIndex={0}
        title={pendingCut ? t('topbar.movePending') : undefined}
        aria-pressed={selected}
        data-symbol-id={s.id}
        onClick={(event) => selectFromEvent(event, s, index)}
        onContextMenu={(event) => openContextMenu(event, s, index)}
        onKeyDown={(event) => handleRowKeyDown(event, s, index)}>
        <span className={`symbol-status ${status.cls === 'bad' ? 'bad' : status.cls}`}
          data-testid={`symbol-status-${s.id}`}
          data-status={fp.status}
          title={`${t(status.key)}${reason}`} />
        <div className="symbol-main">
          <div className="symbol-name">{s.name}</div>
          <div className="symbol-sub">
            {s.pins ? <span className="symbol-meta">{s.pins}p</span> : null}
            {s.mpn ? <span className="symbol-meta symbol-mpn">{s.mpn}</span> : null}
            {!hasLibraryFilter ? (
              <span className="symbol-source" title={s.library_id || ''}>
                {libraryNames?.[s.library_id] || s.library_id || '—'}
              </span>
            ) : null}
            {pendingCut ? (
              <span className="symbol-cut-badge">
                <Icon name="scissors" size={11} className="symbol-cut-icon" />
                {t('topbar.movePending')}
              </span>
            ) : null}
          </div>
        </div>
        <span className={fpClass} title={fpRef}>{fpRef || '—'}</span>
        {/* 类型文字与 Sidebar/Inspector 同源：登记名优先，认不出的 ID 原样显示；Unknown 弱化显示 */}
        <span className={`type-tag${isUnclassified ? ' is-unknown' : ''}`}>
          {typeColor ? <span className="type-swatch" style={{ background: typeColor }} aria-hidden="true" /> : null}
          {typeText}
        </span>
        {showAccessory ? (
          <div className="symbol-accessory">
            <PluginSlot slot="card.accessory"
              ownerProps={{ workspaceId: workspaceId || null, symbol: s, symbolId: s.id, selected }} />
          </div>
        ) : null}
      </div>
    )
  }

  return (
    <div className="symbol-table-shell" data-editing-domain="symbols" onContextMenu={openBlankContextMenu}>
      {error && onRetry && (
        <div className="selection-bar" role="status">
          <span>{error.message || String(error)}</span>
          <button type="button" className="selection-clear" onClick={onRetry}>{t('app.retryLoad')}</button>
        </div>
      )}
      {selection?.ids?.length > 0 && (
        <div className="selection-bar" data-testid="selection-bar">
          <span className="selection-count">
            {t('status.selected', { count: selection.ids.length, total })}
          </span>
          <button type="button" className="selection-clear" onClick={() => onClearSelection?.()}>
            {t('app.clearSelection')}
          </button>
          <div className="selection-actions">
            {['copy', 'cut', 'paste', 'selectAll'].map(commandId => {
              const state = barStates?.[commandId]
              const label = t(`topbar.${commandId}`)
              const reason = state?.disabled ? (reasonLabel(state.reason, t) || '') : ''
              return (
                <button key={commandId} type="button"
                  className={`selection-action${state?.disabled ? ' disabled' : ''}`}
                  disabled={state?.disabled || undefined}
                  aria-label={label}
                  title={reason || `${label} ${shortcutLabel(commandId, editingRuntime.platform())}`}
                  onClick={() => runBarCommand(commandId)}>
                  {label}
                </button>
              )
            })}
          </div>
        </div>
      )}
      <div className="content" ref={contentRef}>
        <div className={listClasses} role="group" aria-label={t('app.symbols')}
          data-virtualized={virtualized ? 'true' : 'false'}>
          <div className="symbol-list-head">
            <span title={t('symbolStatus.legendTooltip')}>
              <span className="symbol-status-head-dot" aria-hidden="true" />
            </span>
            <span>{t('app.columnName')}</span>
            <span className="symbol-col-fp">{t('app.columnFootprint')}</span>
            <span className="symbol-col-type">{t('app.columnType')}</span>
            {showAccessory ? <span>{t('app.columnRelation')}</span> : null}
          </div>
          {virtualized ? (
            <div className="symbol-virtual-track" style={{ height: totalHeight }}>
              <div className="symbol-virtual-window" style={{ transform: `translateY(${topSpacer}px)` }}>
                {visibleSlice.map(renderRow)}
              </div>
            </div>
          ) : (
            visibleSlice.map(renderRow)
          )}
        </div>
      </div>
      {menu && (
        <div ref={menuRef} className="context-menu symbol-context-menu" role="menu"
          style={{ position: 'fixed', left: menu.x, top: menu.y }}
          onContextMenu={(event) => event.preventDefault()}>
          <div className="context-menu-title">{t('topbar.edit')}</div>
          {EDIT_ITEMS.map(item => {
            const state = itemState(item.id)
            return (
              <button key={item.id} type="button" role="menuitem"
                className={`context-menu-item${state.disabled ? ' disabled' : ''}`}
                aria-disabled={state.disabled || undefined}
                title={itemTitle(item)}
                onClick={() => { if (!state.disabled) runMenuCommand(item.id) }}>
                <span>{itemLabel(item)}</span>
                <span className="context-menu-shortcut">{shortcutLabel(item.id, editingRuntime.platform())}</span>
              </button>
            )
          })}
          {selection && selection.ids.length > 0 && (
            <button type="button" role="menuitem" className="context-menu-item"
              onClick={() => { setMenu(null); onClearSelection?.() }}>
              <span>{t('app.clearSelection')}</span>
            </button>
          )}
          {menu.symbol && menuEntries.length > 0 && <div className="context-menu-separator" role="separator" />}
          {menu.symbol && menuEntries.length > 0 && (
            <PluginEntries slot="contextmenu.item"
              ownerProps={{ workspaceId: workspaceId || null, targetKind: 'symbol', target: menu.symbol, symbolId: menu.symbol.id }} />
          )}
        </div>
      )}
    </div>
  )
}
