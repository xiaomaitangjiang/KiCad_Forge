import type { TableProps, ScrollRequest } from './symbols/table-types.ts'
import type { Menu } from './symbols/SymbolContextMenu.tsx'
import SymbolCardRow from './symbols/SymbolCardRow.tsx'
import SymbolContextMenu from './symbols/SymbolContextMenu.tsx'
import SymbolSelectionBar from './symbols/SymbolSelectionBar.tsx'
import SymbolTableEmptyState from './symbols/SymbolTableEmptyState.tsx'
import { useCallback, useEffect, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { useVirtualizer } from '@tanstack/react-virtual'
import { editingRuntime } from '../editing/runtime.ts'
import { isSelected } from '../editing/selection-model.ts'
import { usePluginEntries } from '../hooks/usePluginEntries.ts'

import type { SymbolRow, SymbolSortBy } from '../models/symbol-response.ts'

const VIRTUAL_ROW_THRESHOLD = 200
const ROW_HEIGHT_DEFAULT = 40
const ROW_HEIGHT_COMPACT = 32
const VIRTUAL_OVERSCAN = 10
const STICKY_HEADER_HEIGHT = 32

function escapeAttrValue(value: string) {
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
  hasLibraryFilter = false, search = '', sortBy = 'name', sortDir = 'asc', onToggleSort,
  compact = false,
  typeMap, workspaceId, libraryNames, pendingCutIds, loading, error, onRetry, onCommandResult,
  onOpenSettings, onClearFilters, onClearSearch, scrollRequest = null,
}: TableProps) {
  const { t } = useTranslation()
  const [menu, setMenu] = useState<Menu | null>(null)
  const contentRef = useRef<HTMLDivElement>(null)
  const pendingFocusIndexRef = useRef<number | null>(null)
  const lastScrollRequest = useRef<ScrollRequest | null>(null)
  const menuEntries = usePluginEntries('contextmenu.item')
  const accessoryEntries = usePluginEntries('card.accessory')
  const showAccessory = accessoryEntries.length > 0

  // 结果顺序由 App 提供（当前搜索/筛选/工作空间/排序），这里不再二次过滤，
  // 否则 Shift 连续选择与全选会和状态栏计数不一致。
  const filtered = symbols
  const total = pagination?.total ?? filtered.length
  const fallbackRowAt = useCallback((index: number) => filtered[index], [filtered])
  const rowAt = pagination?.rowAt ?? fallbackRowAt
  const loadWindow = pagination?.loadWindow
  const snapshotEpoch = pagination?.snapshotEpoch
  const queryKey = pagination?.key
  const rowHeight = compact ? ROW_HEIGHT_COMPACT : ROW_HEIGHT_DEFAULT
  const virtualized = total > VIRTUAL_ROW_THRESHOLD

  const rowVirtualizer = useVirtualizer({
    count: virtualized ? total : 0,
    getScrollElement: () => contentRef.current,
    estimateSize: () => rowHeight,
    overscan: VIRTUAL_OVERSCAN,
    scrollPaddingStart: STICKY_HEADER_HEIGHT,
    initialRect: { width: 800, height: 600 },
  })

  useEffect(() => {
    rowVirtualizer.measure()
  }, [rowVirtualizer, rowHeight])

  const virtualItems = virtualized ? rowVirtualizer.getVirtualItems() : []
  const startIndex = virtualized
    ? (virtualItems.length > 0 ? virtualItems[0].index : 0)
    : 0
  const endIndex = virtualized
    ? (virtualItems.length > 0 ? virtualItems[virtualItems.length - 1].index + 1 : Math.min(total, 40))
    : total
  const topSpacer = virtualized && virtualItems.length > 0 ? virtualItems[0].start : 0
  const totalHeight = virtualized ? rowVirtualizer.getTotalSize() : total * rowHeight

  const scrollToIndex = useCallback((index: number, { align = 'auto' }: { align?: 'auto' | 'center' } = {}) => {
    if (total === 0) return
    const clamped = Math.max(0, Math.min(total - 1, Math.floor(index)))
    if (virtualized) {
      rowVirtualizer.scrollToIndex(clamped, { align })
      return
    }
    const el = contentRef.current
    if (!el) return
    const itemTop = clamped * rowHeight
    const itemBottom = itemTop + rowHeight
    const usable = Math.max(rowHeight, el.clientHeight - STICKY_HEADER_HEIGHT)
    if (align === 'center') {
      el.scrollTop = Math.max(0, Math.round(itemTop - (usable - rowHeight) / 2))
    } else if (itemTop < el.scrollTop) {
      el.scrollTop = itemTop
    } else if (itemBottom > el.scrollTop + usable) {
      el.scrollTop = Math.max(0, itemBottom - usable)
    }
  }, [total, virtualized, rowVirtualizer, rowHeight])

  useEffect(() => {
    if (!menu) return undefined
    const closeOnScroll = () => setMenu(null)
    window.addEventListener('scroll', closeOnScroll, true)
    return () => window.removeEventListener('scroll', closeOnScroll, true)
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
    const node = contentRef.current.querySelector<HTMLElement>(`[data-symbol-id="${escapeAttrValue(targetId)}"]`)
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

  function selectFromEvent(event: React.MouseEvent | React.KeyboardEvent, symbol: SymbolRow, index: number) {
    const mode = event.shiftKey ? 'range' : ((event.ctrlKey || event.metaKey) ? 'toggle' : 'single')
    onSelect?.(symbol, { mode, index })
  }

  function focusIndex(nextIndex: number) {
    if (total === 0) return
    const clamped = Math.max(0, Math.min(total - 1, nextIndex))
    const target = rowAt(clamped)
    pendingFocusIndexRef.current = clamped
    scrollToIndex(clamped, { align: 'auto' })
    if (!target) return
    const existing = contentRef.current?.querySelector<HTMLElement>(`[data-symbol-id="${escapeAttrValue(target.id)}"]`)
    if (existing) {
      pendingFocusIndexRef.current = null
      existing.focus({ preventScroll: true })
    }
  }

  function handleRowKeyDown(event: React.KeyboardEvent, symbol: SymbolRow, index: number) {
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

  function menuPosition(event: React.MouseEvent) {
    const width = 224
    const height = 278
    return {
      x: Math.max(8, Math.min(event.clientX, (window.innerWidth || 1024) - width - 8)),
      y: Math.max(8, Math.min(event.clientY, (window.innerHeight || 768) - height - 8)),
    }
  }

  function openContextMenu(event: React.MouseEvent, symbol: SymbolRow, index: number) {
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
  function openBlankContextMenu(event: React.MouseEvent) {
    const target = event.target instanceof Element ? event.target : null
    if (target?.closest('.symbol-card')) return      // 卡片菜单由卡片处理器负责
    if (target?.closest('.context-menu')) return     // 菜单内部右键保持菜单不动
    event.preventDefault()
    const frozen = editingRuntime.freeze('objects')
    setMenu({ ...menuPosition(event), frozen, symbol: null })
  }

  const listClasses = `symbol-list${showAccessory ? '' : ' no-accessory'}${compact ? ' density-compact' : ''}`
  const renderSkeleton = (key: React.Key) => (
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

  if (total === 0) return (
    <div className="symbol-table-shell" data-editing-domain="symbols">
      <div key="symbol-viewport" className="content" ref={contentRef}>
        <SymbolTableEmptyState
          error={error} loading={loading} onRetry={onRetry} filter={filter}
          issueFilter={issueFilter} hasLibraryFilter={hasLibraryFilter} search={search}
          onOpenSettings={onOpenSettings} onClearFilters={onClearFilters}
          onClearSearch={onClearSearch} listClasses={listClasses} showAccessory={showAccessory}
          renderSkeleton={renderSkeleton} />
      </div>
    </div>
  )

  const visibleSlice = pagination
    ? Array.from({ length: endIndex - startIndex }, (_, offset) => rowAt(startIndex + offset))
    : (virtualized ? filtered.slice(startIndex, endIndex) : filtered)
  const baseIndex = virtualized ? startIndex : 0

  const renderRow = (s: SymbolRow | undefined, offset: number) => {
    const index = baseIndex + offset
    if (!s) return renderSkeleton(`loading-${index}`)
    return <SymbolCardRow
      key={s.id} s={s} index={index} selection={selection} pendingCutIds={pendingCutIds}
      typeMap={typeMap} hasLibraryFilter={hasLibraryFilter} libraryNames={libraryNames}
      workspaceId={workspaceId} showAccessory={showAccessory} selectFromEvent={selectFromEvent}
      openContextMenu={openContextMenu} handleRowKeyDown={handleRowKeyDown} />
  }

  const renderSortHead = (col: SymbolSortBy, label: React.ReactNode, className?: string, title?: string) => {
    const active = sortBy === col
    const ariaSort = active ? (sortDir === 'desc' ? 'descending' : 'ascending') : 'none'
    const indicator = active ? (sortDir === 'desc' ? ' ↓' : ' ↑') : ''
    if (!onToggleSort) {
      return <span className={className} title={title}>{label}</span>
    }
    return (
      <button
        type="button"
        className={`symbol-head-sort${className ? ` ${className}` : ''}${active ? ' is-sorted' : ''}`}
        data-testid={`symbol-sort-col-${col}`}
        aria-sort={ariaSort}
        title={title}
        onClick={() => onToggleSort(col)}
      >
        {label}
        {indicator ? <span className="symbol-sort-arrow" aria-hidden="true">{indicator}</span> : null}
      </button>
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
        <SymbolSelectionBar
          selection={selection} onClearSelection={onClearSelection}
          onCommandResult={onCommandResult} total={total} />
      )}
      <div key="symbol-viewport" className="content" ref={contentRef}>
        <div className={listClasses} role="group" aria-label={t('app.symbols')}
          data-virtualized={virtualized ? 'true' : 'false'}>
          <div className="symbol-list-head">
            {renderSortHead('status', <span className="symbol-status-head-dot" aria-hidden="true" />, 'symbol-col-status', t('symbolStatus.legendTooltip'))}
            {renderSortHead('name', t('app.columnName'), 'symbol-col-main')}
            {renderSortHead('footprint', t('app.columnFootprint'), 'symbol-col-fp')}
            {renderSortHead('type', t('app.columnType'), 'symbol-col-type')}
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
        <SymbolContextMenu
          close={() => setMenu(null)} hasEntries={menuEntries.length > 0} selection={selection}
          onClearSelection={onClearSelection} workspaceId={workspaceId}
          onCommandResult={onCommandResult} menu={menu} />
      )}
    </div>
  )
}
