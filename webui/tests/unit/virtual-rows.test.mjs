import test from 'node:test'
import assert from 'node:assert/strict'
import {
  ROW_HEIGHT_COMPACT,
  ROW_HEIGHT_DEFAULT,
  VIRTUAL_OVERSCAN,
  VIRTUAL_ROW_THRESHOLD,
  computeScrollOffsetForIndex,
  computeVirtualRange,
} from '../../src/components/useVirtualRows.js'

test('lists at or below threshold render all rows without virtualization', () => {
  for (const totalCount of [0, 1, 50, VIRTUAL_ROW_THRESHOLD]) {
    const range = computeVirtualRange({
      totalCount,
      scrollTop: 500,
      viewportHeight: 400,
      rowHeight: ROW_HEIGHT_DEFAULT,
    })
    assert.equal(range.virtualized, false)
    assert.equal(range.startIndex, 0)
    assert.equal(range.endIndex, totalCount)
    assert.equal(range.topSpacer, 0)
    assert.equal(range.bottomSpacer, 0)
    assert.equal(range.totalHeight, totalCount * ROW_HEIGHT_DEFAULT)
  }
})

test('large lists render only viewport plus overscan and keep exact total spacer height', () => {
  const totalCount = 22854
  const rowHeight = ROW_HEIGHT_DEFAULT
  const viewportHeight = 600 // 15 visible rows
  const top = computeVirtualRange({ totalCount, scrollTop: 0, viewportHeight, rowHeight, overscan: 10 })
  assert.equal(top.virtualized, true)
  assert.equal(top.startIndex, 0)
  assert.equal(top.endIndex, 25)
  assert.equal(top.topSpacer, 0)
  assert.equal(top.bottomSpacer, (totalCount - 25) * rowHeight)
  assert.ok(top.endIndex - top.startIndex <= 60)

  const middle = computeVirtualRange({ totalCount, scrollTop: 40000, viewportHeight, rowHeight, overscan: 10 })
  assert.equal(middle.startIndex, 990)
  assert.equal(middle.endIndex, 1025)
  assert.equal(middle.topSpacer + (middle.endIndex - middle.startIndex) * rowHeight + middle.bottomSpacer, totalCount * rowHeight)

  const bottom = computeVirtualRange({
    totalCount,
    scrollTop: totalCount * rowHeight,
    viewportHeight,
    rowHeight,
    overscan: 10,
  })
  assert.equal(bottom.endIndex, totalCount)
  assert.equal(bottom.bottomSpacer, 0)
  assert.ok(bottom.startIndex <= totalCount)
})

test('viewport resize and compact row height recalculate rendered window accurately', () => {
  const totalCount = 5000
  const small = computeVirtualRange({
    totalCount,
    scrollTop: 3200,
    viewportHeight: 320,
    rowHeight: ROW_HEIGHT_COMPACT,
    overscan: VIRTUAL_OVERSCAN,
  })
  const large = computeVirtualRange({
    totalCount,
    scrollTop: 3200,
    viewportHeight: 960,
    rowHeight: ROW_HEIGHT_COMPACT,
    overscan: VIRTUAL_OVERSCAN,
  })
  assert.equal(small.startIndex, 90)
  assert.equal(small.endIndex, 120)
  assert.equal(large.startIndex, 90)
  assert.equal(large.endIndex, 140)
})

test('computeScrollOffsetForIndex scrolls only when needed and clamps bounds', () => {
  const totalCount = 20000
  const rowHeight = ROW_HEIGHT_DEFAULT
  const viewportHeight = 432 // 32px sticky header + 400px (10 rows)

  // Already visible row (index 5 in [0..9]) → no scroll
  assert.equal(computeScrollOffsetForIndex({
    index: 5, totalCount, scrollTop: 0, viewportHeight, rowHeight, stickyHeaderHeight: 32,
  }), null)

  // Below viewport (index 12) → bring bottom into view
  assert.equal(computeScrollOffsetForIndex({
    index: 12, totalCount, scrollTop: 0, viewportHeight, rowHeight, stickyHeaderHeight: 32,
  }), 13 * rowHeight - 400)

  // Above viewport (index 4 when scrolled to 400) → bring top into view
  assert.equal(computeScrollOffsetForIndex({
    index: 4, totalCount, scrollTop: 400, viewportHeight, rowHeight, stickyHeaderHeight: 32,
  }), 4 * rowHeight)

  // Center alignment clamps within [0, maxScroll]
  const centered = computeScrollOffsetForIndex({
    index: 10000, totalCount, scrollTop: 0, viewportHeight, rowHeight, stickyHeaderHeight: 32, align: 'center',
  })
  assert.equal(centered, 10000 * rowHeight - (400 - rowHeight) / 2)

  // Out-of-bounds indices clamp cleanly
  assert.equal(computeScrollOffsetForIndex({
    index: -5, totalCount, scrollTop: 200, viewportHeight, rowHeight, stickyHeaderHeight: 32,
  }), 0)
  assert.equal(computeScrollOffsetForIndex({
    index: 99999, totalCount, scrollTop: 0, viewportHeight, rowHeight, stickyHeaderHeight: 32,
  }), totalCount * rowHeight + 32 - viewportHeight)
  assert.equal(computeScrollOffsetForIndex({
    index: 0, totalCount: 0, scrollTop: 0, viewportHeight, rowHeight,
  }), null)
})
