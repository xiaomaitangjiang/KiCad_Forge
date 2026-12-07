// 固定行高窗口化渲染（P1）：大库时只把可视区与上下缓冲行放进 DOM。
// 低于阈值时全量渲染，保证既有小数据集用例与行为完全一致。
import { useCallback, useEffect, useState } from 'react'

interface RangeOptions {
  totalCount: number
  scrollTop?: number
  viewportHeight?: number
  rowHeight?: number
  threshold?: number
  overscan?: number
}
interface OffsetOptions extends RangeOptions { index: number; stickyHeaderHeight?: number; align?: 'center' | 'auto' }
interface VirtualOptions extends RangeOptions { containerRef: React.RefObject<HTMLElement | null>; stickyHeaderHeight?: number }

export const VIRTUAL_ROW_THRESHOLD = 200
export const ROW_HEIGHT_DEFAULT = 40
export const ROW_HEIGHT_COMPACT = 32
export const VIRTUAL_OVERSCAN = 10

/// 纯窗口区间计算，方便单元测试直接覆盖边界条件。
export function computeVirtualRange({
  totalCount,
  scrollTop = 0,
  viewportHeight = 0,
  rowHeight = ROW_HEIGHT_DEFAULT,
  overscan = VIRTUAL_OVERSCAN,
  threshold = VIRTUAL_ROW_THRESHOLD,
}: RangeOptions) {
  const count = Math.max(0, Number.isFinite(totalCount) ? Math.floor(totalCount) : 0)
  const h = Math.max(1, Number.isFinite(rowHeight) ? rowHeight : ROW_HEIGHT_DEFAULT)
  if (count <= threshold) {
    return {
      virtualized: false,
      startIndex: 0,
      endIndex: count,
      topSpacer: 0,
      bottomSpacer: 0,
      totalHeight: count * h,
    }
  }
  const top = Math.max(0, Number.isFinite(scrollTop) ? scrollTop : 0)
  const viewport = Math.max(h, Number.isFinite(viewportHeight) && viewportHeight > 0 ? viewportHeight : h * 20)
  const buffer = Math.max(0, Number.isFinite(overscan) ? Math.floor(overscan) : VIRTUAL_OVERSCAN)
  const startIndex = Math.max(0, Math.min(count, Math.floor(top / h) - buffer))
  const endIndex = Math.max(startIndex, Math.min(count, Math.ceil((top + viewport) / h) + buffer))
  const topSpacer = startIndex * h
  const bottomSpacer = Math.max(0, (count - endIndex) * h)
  return {
    virtualized: true,
    startIndex,
    endIndex,
    topSpacer,
    bottomSpacer,
    totalHeight: count * h,
  }
}

/// 计算滚动到指定索引的目标 scrollTop；已在可视区内（auto 对齐）时返回 null。
export function computeScrollOffsetForIndex({
  index,
  totalCount,
  scrollTop = 0,
  viewportHeight = 0,
  rowHeight = ROW_HEIGHT_DEFAULT,
  stickyHeaderHeight = 0,
  align = 'auto',
}: OffsetOptions) {
  const count = Math.max(0, Number.isFinite(totalCount) ? Math.floor(totalCount) : 0)
  if (count === 0) return null
  const clamped = Math.max(0, Math.min(count - 1, Math.floor(index)))
  const h = Math.max(1, Number.isFinite(rowHeight) ? rowHeight : ROW_HEIGHT_DEFAULT)
  const header = Math.max(0, Number.isFinite(stickyHeaderHeight) ? stickyHeaderHeight : 0)
  const viewport = Math.max(h + header, Number.isFinite(viewportHeight) && viewportHeight > 0 ? viewportHeight : h * 20)
  const itemTop = clamped * h
  const itemBottom = itemTop + h
  const maxScroll = Math.max(0, count * h + header - viewport)

  if (align === 'center') {
    const usable = Math.max(h, viewport - header)
    const centered = itemTop - (usable - h) / 2
    return Math.max(0, Math.min(maxScroll, Math.round(centered)))
  }

  const currentTop = Math.max(0, Number.isFinite(scrollTop) ? scrollTop : 0)
  const visibleBottom = currentTop + viewport - header
  if (itemTop < currentTop) {
    return Math.max(0, Math.min(maxScroll, Math.round(itemTop)))
  }
  if (itemBottom > visibleBottom) {
    return Math.max(0, Math.min(maxScroll, Math.round(itemBottom - (viewport - header))))
  }
  return null
}

/// 绑定滚动容器，返回当前渲染窗口与索引定位方法。
export function useVirtualRows({
  containerRef,
  totalCount,
  rowHeight = ROW_HEIGHT_DEFAULT,
  overscan = VIRTUAL_OVERSCAN,
  threshold = VIRTUAL_ROW_THRESHOLD,
  stickyHeaderHeight = 32,
}: VirtualOptions) {
  const [scrollTop, setScrollTop] = useState(0)
  const [viewportHeight, setViewportHeight] = useState(0)

  useEffect(() => {
    const el = containerRef?.current
    if (!el) return undefined
    let frame = 0
    const syncScroll = () => {
      frame = 0
      const next = el.scrollTop || 0
      setScrollTop((previous) => (previous === next ? previous : next))
    }
    const onScroll = () => {
      if (!frame && typeof requestAnimationFrame === 'function') {
        frame = requestAnimationFrame(syncScroll)
      } else if (typeof requestAnimationFrame !== 'function') {
        syncScroll()
      }
    }
    const measure = () => {
      const next = Math.round(el.clientHeight || 0)
      setViewportHeight((previous) => (previous === next ? previous : next))
    }
    measure()
    syncScroll()
    el.addEventListener('scroll', onScroll, { passive: true })
    let observer: ResizeObserver | null = null
    if (typeof ResizeObserver !== 'undefined') {
      observer = new ResizeObserver(measure)
      observer.observe(el)
    } else if (typeof window !== 'undefined') {
      window.addEventListener('resize', measure)
    }
    return () => {
      if (frame && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(frame)
      el.removeEventListener('scroll', onScroll)
      if (observer) observer.disconnect()
      else if (typeof window !== 'undefined') window.removeEventListener('resize', measure)
    }
  }, [containerRef, totalCount])

  const range = computeVirtualRange({
    totalCount,
    scrollTop,
    viewportHeight,
    rowHeight,
    overscan,
    threshold,
  })

  const scrollToIndex = useCallback((index: number, { align = 'auto' }: Pick<OffsetOptions, 'align'> = {}) => {
    const el = containerRef?.current
    if (!el || totalCount <= 0) return
    const nextTop = computeScrollOffsetForIndex({
      index,
      totalCount,
      scrollTop: el.scrollTop || 0,
      viewportHeight: el.clientHeight || viewportHeight,
      rowHeight,
      stickyHeaderHeight,
      align,
    })
    if (nextTop !== null) {
      el.scrollTop = nextTop
      setScrollTop(nextTop)
    }
  }, [containerRef, totalCount, viewportHeight, rowHeight, stickyHeaderHeight])

  return {
    ...range,
    scrollTop,
    viewportHeight,
    scrollToIndex,
  }
}
