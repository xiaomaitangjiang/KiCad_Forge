/* eslint-disable react/only-export-components -- 浏览器测试薄壳，无产品组件导出 */
import { useCallback, useEffect, useMemo, useRef, useState, useSyncExternalStore } from 'react'
import { createRoot } from 'react-dom/client'
import { flushSync } from 'react-dom'
import '../../src/i18n'
import '../../src/ui/controls.css'
import '../../src/App.css'
import SymbolTable from '../../src/components/SymbolTable'
import { buildTypeMap } from '../../src/lib/typeMetadata'
import { createSymbolPageModel } from '../../src/models/symbol-pages'
import {
  clearSelection, emptySelection, selectOnly, toggleSelection,
} from '../../src/editing/selection-model.ts'

const COUNT = 20000
const TYPES = [
  { id: 'type-res', name: 'Resistor', icon: '', color: '#d97706' },
  { id: 'type-cap', name: 'Capacitor', icon: '', color: '#2563eb' },
  { id: 'type-ic', name: 'IC', icon: '', color: '#7c3aed' },
]

function makeSymbols(count) {
  const list = new Array(count)
  for (let i = 0; i < count; i++) {
    const padded = String(i).padStart(5, '0')
    const type = TYPES[i % TYPES.length]
    list[i] = {
      id: `sym-${padded}`,
      name: `COMP_${padded}`,
      library_id: i % 2 === 0 ? 'lib-a' : 'lib-b',
      library: i % 2 === 0 ? 'Device' : 'MCU_ST',
      type: type.id,
      footprint: i % 5 === 0 ? '' : `Package_SMD:R_0603_${padded}`,
      footprint_status: i % 5 === 0 ? 'unbound' : 'valid',
      has_footprint: i % 5 !== 0,
      has_3d_model: i % 3 === 0,
      model_status: i % 3 === 0 ? 'valid' : 'unbound',
    }
  }
  return list
}

const SYMBOLS = makeSymbols(COUNT)
const TYPE_MAP = buildTypeMap(TYPES)
const LIB_NAMES = new Map([['lib-a', 'Device'], ['lib-b', 'MCU_ST']])

function nextFrames(n = 2) {
  return new Promise(resolve => {
    let remaining = n
    const tick = () => {
      remaining -= 1
      if (remaining <= 0) resolve()
      else requestAnimationFrame(tick)
    }
    requestAnimationFrame(tick)
  })
}

function assert(cond, msg) {
  if (!cond) throw new Error(msg)
}

function assertEq(actual, expected, msg) {
  if (actual !== expected) {
    throw new Error(`${msg}: expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`)
  }
}

function Harness({ apiRef }) {
  const [selection, setSelection] = useState(emptySelection)
  const [compact, setCompact] = useState(false)
  const [scrollRequest, setScrollRequest] = useState(null)
  const calls = useRef([])
  const blocked = useRef(null)
  const anchor = useRef(0)
  const [model] = useState(() => createSymbolPageModel({ read: async request => {
    calls.current.push(request)
    if (blocked.current) await blocked.current.promise
    const { offset, limit, fields } = request
    const items = SYMBOLS.slice(offset, offset + limit)
    return { ...fields === 'ids' ? { ids: items.map(row => row.id) } : { items },
      offset, limit, total: COUNT, instance_id: 'fixture', data_revision: 1,
      facets: { workspace_total: COUNT, type_counts: [] } }
  } }))
  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  useEffect(() => {
    void model.refresh({})
    return model.invalidate
  }, [model])

  const handleSelect = useCallback((symbol, options) => {
    const mode = options?.mode || 'single'
    if (mode === 'range') {
      const first = Math.min(anchor.current, options.index)
      const last = Math.max(anchor.current, options.index)
      void model.readRange(first, last).then(ids => setSelection({ ids, activeId: symbol.id, anchorId: ids[0] }))
      return
    }
    anchor.current = options.index
    setSelection(prev => {
      if (mode === 'toggle') return toggleSelection(prev, symbol.id)
      return selectOnly(symbol.id)
    })
  }, [model])

  const handleClear = useCallback(() => {
    setSelection(clearSelection())
  }, [])

  const state = useMemo(() => ({
    selection,
    compact,
    setCompact,
    setScrollRequest,
    calls: calls.current,
    pausePages() {
      let resume
      const promise = new Promise(resolve => { resume = resolve })
      blocked.current = { promise }
      return () => { blocked.current = null; resume() }
    },
    clearSelection: handleClear,
  }), [selection, compact, handleClear])

  apiRef.current = state

  return (
    <div className="app vlist-stage">
      <SymbolTable
        symbols={[...snapshot.pages.values()].flat()}
        pagination={{ ...snapshot, total: snapshot.total ?? 0, rowAt: model.rowAt, loadWindow: model.loadWindow }}
        selection={selection}
        onSelect={handleSelect}
        onClearSelection={handleClear}
        filter={null}
        issueFilter={false}
        hasLibraryFilter={false}
        search=""
        compact={compact}
        typeMap={TYPE_MAP}
        workspaceId=""
        libraryNames={LIB_NAMES}
        loading={snapshot.total === null}
        scrollRequest={scrollRequest}
      />
    </div>
  )
}

async function runSuite() {
  const container = document.getElementById('root')
  const root = createRoot(container)
  const apiRef = { current: null }
  const results = []
  const metrics = {}

  async function scenario(name, fn) {
    await fn()
    results.push({ name, ok: true })
  }

  await scenario('component table keeps its frame through loading, failure, empty, and success', async () => {
    for (const dark of [false, true]) {
      let shell, viewport, borderColor
      for (const phase of ['loading', 'failure', 'empty', 'success']) {
        const symbols = phase === 'success' ? SYMBOLS.slice(0, 2) : []
        flushSync(() => root.render(<div className={`app vlist-stage${dark ? ' dark' : ''}`} style={{ width: 420 }}>
          <SymbolTable symbols={symbols} selection={emptySelection()} typeMap={TYPE_MAP} libraryNames={LIB_NAMES}
            pagination={{ total: symbols.length }} loading={phase === 'loading'}
            error={phase === 'failure' ? new Error('controlled page failure') : null} onRetry={() => {}} />
        </div>))
        const frame = container.querySelector('.symbol-table-shell')
        const body = frame.querySelector('.content')
        const style = getComputedStyle(frame)
        assertEq(style.borderTopWidth, '1px', `${phase} frame width`)
        if (!shell) { shell = frame; viewport = body; borderColor = style.borderTopColor }
        assertEq(frame, shell, `${phase} keeps the same shell`)
        assertEq(body, viewport, `${phase} keeps the same scroll container`)
        assertEq(style.borderTopColor, borderColor, `${phase} keeps the theme border`)
        if (phase === 'failure') assert(body.querySelector('button'), 'retry remains available')
        if (phase === 'success') assert(body.querySelector('.symbol-card'), 'retry can display rows')
      }
    }
  })

  // 1. Initial render of 20,000 rows: latency < 150ms & DOM cards <= 80
  await scenario('initial render 20,000 rows (<150ms, <=80 DOM nodes)', async () => {
    const t0 = performance.now()
    flushSync(() => {
      root.render(<Harness apiRef={apiRef} />)
    })
    await nextFrames(2)
    const renderMs = Math.round((performance.now() - t0) * 10) / 10
    metrics.initialRenderMs = renderMs

    const list = container.querySelector('.symbol-list')
    assertEq(list?.dataset.virtualized, 'true', 'virtualization should activate above 200 rows')

    const cards = container.querySelectorAll('.symbol-card')
    metrics.initialCardCount = cards.length
    assert(cards.length > 0 && cards.length <= 80,
      `expected 1..80 rendered .symbol-card nodes, got ${cards.length}`)
    assert(renderMs < 150, `initial render took ${renderMs}ms (budget: <150ms)`)

    const firstRect = cards[0].getBoundingClientRect()
    metrics.defaultRowHeightPx = Math.round(firstRect.height * 10) / 10
    assert(Math.abs(firstRect.height - 40) <= 1,
      `expected default row height ~40px, got ${firstRect.height}`)

    const content = container.querySelector('.content')
    assert(content.scrollHeight >= COUNT * 40,
      `expected scrollHeight >= ${COUNT * 40}, got ${content.scrollHeight}`)
    assertEq(apiRef.current.calls.length, 1, 'first view needs a single request')
  })

  // 2. Scroll to the very bottom: 20,000th item is visible and clickable
  await scenario('scroll to bottom renders and selects row 20,000', async () => {
    const content = container.querySelector('.content')
    const resume = apiRef.current.pausePages()
    content.scrollTop = content.scrollHeight
    content.dispatchEvent(new Event('scroll'))
    await nextFrames(3)
    assert(container.querySelector('.skeleton-row'), 'unloaded viewport shows fixed-height placeholders')
    assertEq(apiRef.current.calls.at(-1).offset, 19800, 'jump directly to the last page')
    resume()
    await nextFrames(3)

    const cards = container.querySelectorAll('.symbol-card')
    metrics.bottomCardCount = cards.length
    assert(cards.length > 0 && cards.length <= 80,
      `expected <=80 cards at bottom, got ${cards.length}`)

    const lastCard = container.querySelector('[data-symbol-id="sym-19999"]')
    assert(lastCard, 'last symbol sym-19999 should be rendered after scrolling to bottom')

    const contentRect = content.getBoundingClientRect()
    const cardRect = lastCard.getBoundingClientRect()
    assert(cardRect.bottom > contentRect.top && cardRect.top < contentRect.bottom,
      `sym-19999 should be inside visible viewport`)

    lastCard.click()
    await nextFrames(2)
    assertEq(apiRef.current.selection.activeId, 'sym-19999', 'clicking last card selects sym-19999')
    assertEq(apiRef.current.selection.ids.length, 1, 'single click selects 1 item')
  })

  // 3. Shift-click range selection across unrendered rows (0 -> 19,999 = 20,000 selected)
  await scenario('Shift range selection across unrendered rows selects all 20,000', async () => {
    const content = container.querySelector('.content')
    content.scrollTop = 0
    content.dispatchEvent(new Event('scroll'))
    await nextFrames(3)

    const firstCard = container.querySelector('[data-symbol-id="sym-00000"]')
    assert(firstCard, 'sym-00000 should be rendered at top')
    firstCard.click()
    await nextFrames(2)
    assertEq(apiRef.current.selection.ids.length, 1, 'anchor set at sym-00000')

    content.scrollTop = content.scrollHeight
    content.dispatchEvent(new Event('scroll'))
    await nextFrames(3)

    const lastCard = container.querySelector('[data-symbol-id="sym-19999"]')
    assert(lastCard, 'sym-19999 should be rendered at bottom')
    lastCard.dispatchEvent(new MouseEvent('click', { bubbles: true, shiftKey: true }))
    await nextFrames(2)

    assertEq(apiRef.current.selection.ids.length, COUNT,
      'Shift-click from row 0 to row 19,999 must select all 20,000 items')
    assert(apiRef.current.calls.some(request => request.fields === 'ids'), 'missing range is fetched as IDs')

    const bar = container.querySelector('[data-testid="selection-bar"]')
    assert(bar, 'selection bar must be visible')
    const barRect = bar.getBoundingClientRect()
    const shellRect = container.querySelector('.symbol-table-shell').getBoundingClientRect()
    assert(barRect.top >= shellRect.top - 1 && barRect.bottom <= shellRect.top + 80,
      'selection bar must remain pinned at the top of .symbol-table-shell even when scrolled to bottom')
  })

  // 4. Keyboard navigation: 50 consecutive ArrowDown presses retain focus + End/Home jumps
  await scenario('50x ArrowDown + End + Home retain focus without dropping activeElement', async () => {
    apiRef.current.clearSelection()
    const content = container.querySelector('.content')
    content.scrollTop = 0
    content.dispatchEvent(new Event('scroll'))
    await nextFrames(3)

    const firstCard = container.querySelector('[data-symbol-id="sym-00000"]')
    assert(firstCard, 'sym-00000 should be rendered')
    firstCard.focus()
    firstCard.click()
    await nextFrames(2)
    assertEq(document.activeElement?.dataset?.symbolId, 'sym-00000', 'initial focus on sym-00000')

    for (let step = 1; step <= 50; step++) {
      const current = document.activeElement
      assert(current?.classList.contains('symbol-card'),
        `focus lost before ArrowDown step ${step}: activeElement=${current?.tagName}`)
      current.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true, cancelable: true }))
      await nextFrames(2)
      const expectedId = `sym-${String(step).padStart(5, '0')}`
      assertEq(document.activeElement?.dataset?.symbolId, expectedId,
        `ArrowDown step ${step} focus mismatch`)
    }
    document.activeElement.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true }))
    await nextFrames(2)
    assertEq(apiRef.current.selection.activeId, 'sym-00050', 'Enter after 50x ArrowDown selects sym-00050')

    // End jumps to last row with focus preserved
    document.activeElement.dispatchEvent(new KeyboardEvent('keydown', { key: 'End', bubbles: true, cancelable: true }))
    await nextFrames(3)
    assertEq(document.activeElement?.dataset?.symbolId, 'sym-19999', 'End focuses sym-19999')

    // Home jumps back to first row with focus preserved
    document.activeElement.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home', bubbles: true, cancelable: true }))
    await nextFrames(3)
    assertEq(document.activeElement?.dataset?.symbolId, 'sym-00000', 'Home focuses sym-00000')
  })

  // 5. scrollRequest jumps directly to mid-list row
  await scenario('scrollRequest brings target sym-12345 into viewport', async () => {
    flushSync(() => {
      apiRef.current.setScrollRequest({ id: 'sym-12345', index: 12345, nonce: 1 })
    })
    await nextFrames(4)
    const target = container.querySelector('[data-symbol-id="sym-12345"]')
    assert(target, 'sym-12345 should be rendered after scrollRequest')
    const contentRect = container.querySelector('.content').getBoundingClientRect()
    const cardRect = target.getBoundingClientRect()
    assert(cardRect.bottom > contentRect.top && cardRect.top < contentRect.bottom,
      'sym-12345 should be inside visible viewport')
  })

  // 6. Compact mode switches row height to 32px while keeping DOM bounded
  await scenario('compact mode uses 32px rows and keeps <=80 DOM cards', async () => {
    flushSync(() => {
      apiRef.current.setCompact(true)
    })
    await nextFrames(3)
    const list = container.querySelector('.symbol-list')
    assert(list.classList.contains('density-compact'), 'list should have .density-compact class')
    const cards = container.querySelectorAll('.symbol-card')
    metrics.compactCardCount = cards.length
    assert(cards.length > 0 && cards.length <= 80,
      `expected <=80 cards in compact mode, got ${cards.length}`)
    const rect = cards[0].getBoundingClientRect()
    metrics.compactRowHeightPx = Math.round(rect.height * 10) / 10
    assert(Math.abs(rect.height - 32) <= 1,
      `expected compact row height ~32px, got ${rect.height}`)
  })

  // 7. Computed font-size audit: no visible text element below 11px
  await scenario('no rendered text element has computed font-size < 11px', async () => {
    const violations = []
    for (const el of container.querySelectorAll('*')) {
      const style = getComputedStyle(el)
      if (style.display === 'none' || style.visibility === 'hidden') continue
      const hasDirectText = [...el.childNodes].some(
        n => n.nodeType === Node.TEXT_NODE && n.textContent.trim().length > 0
      )
      if (!hasDirectText) continue
      const size = parseFloat(style.fontSize)
      if (Number.isFinite(size) && size < 11) {
        violations.push({ tag: el.tagName, cls: el.className, text: el.textContent.trim().slice(0, 30), size })
      }
    }
    assertEq(violations.length, 0,
      `found elements with font-size < 11px: ${JSON.stringify(violations)}`)
  })

  root.unmount()
  return { ok: true, count: results.length, results, metrics }
}

window.__VIRTUAL_LIST_HARNESS__ = { run: runSuite }
