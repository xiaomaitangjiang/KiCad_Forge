import * as React from 'react'
import type {
  FootprintGraphicDiffResult, GraphicBox, GraphicView, PluginModalProps, SymbolGraphicDiffResult,
} from '@kiforge/plugin-sdk'
import type { CanvasState, GitGraphicModel, GraphicItem } from './graphic-model'
import { useT } from './i18n'

const svgNamespace = 'http://www.w3.org/2000/svg'
const attributes: Record<string, readonly string[]> = {
  svg: ['xmlns', 'viewBox'],
  g: ['class', 'data-layer', 'data-layer-group'],
  path: ['d', 'stroke', 'stroke-width', 'fill', 'class', 'stroke-dasharray', 'stroke-linejoin', 'stroke-linecap'],
  text: ['transform', 'font-size', 'text-anchor', 'dominant-baseline', 'fill'],
  tspan: ['x', 'dy', 'text-decoration'],
}

export function parseGraphicSvg(source: string): SVGSVGElement | null {
  const doc = new DOMParser().parseFromString(source, 'image/svg+xml')
  const root = doc.documentElement
  if (doc.doctype || root.localName !== 'svg' || root.namespaceURI !== svgNamespace) return null
  for (const element of [root, ...Array.from(root.querySelectorAll('*'))]) {
    const allowed = attributes[element.localName]
    if (!allowed || element.namespaceURI !== svgNamespace) return null
    for (const attribute of Array.from(element.attributes)) {
      const { name, value } = attribute
      if (!allowed.includes(name)) return null
      if ((name === 'fill' || name === 'stroke') && !/^(?:none|#[0-9a-f]{6})$/i.test(value)) return null
      if (name === 'transform' && !/^translate\([-0-9. ]+\) rotate\([-0-9.]+\)( scale\(-1 1\))?$/.test(value)) return null
      if (name === 'd' && !/^[MACLZ0-9 .-]+$/.test(value)) return null
      if (name === 'class' && !value.split(' ').every(token => [
        'kf-ink', 'kf-diff-removed', 'kf-diff-added', 'kf-diff-unchanged', 'kf-pin',
        'kf-drill', 'kf-pad-number', 'kf-background-fill',
      ].includes(token))) return null
    }
  }
  return document.importNode(root, true) as unknown as SVGSVGElement
}

function adjustedView(box: GraphicBox, camera: Pick<CanvasState, 'x' | 'y' | 'zoom'>): GraphicBox {
  const [x, y, width, height] = box
  const w = width / camera.zoom
  const h = height / camera.zoom
  return [x + (width - w) / 2 + camera.x, y + (height - h) / 2 + camera.y, w, h]
}

function GraphicCanvas({ source, title, empty, box, camera, update, overlay = false }: {
  source: string | null; title: string; empty: string; box: GraphicBox
  camera: CanvasState; update: (value: CanvasState) => void; overlay?: boolean
}) {
  const t = useT()
  const container = React.useRef<HTMLDivElement>(null)
  const latest = React.useRef({ box, camera, update })
  latest.current = { box, camera, update }
  const element = React.useMemo(() => {
    const svg = source ? parseGraphicSvg(source) : null
    if (svg && overlay) {
      // Composite each revision once, including coincident copper, mask and paste.
      for (const state of ['unchanged', 'removed', 'added']) {
        const marks = svg.querySelectorAll(':scope > .kf-diff-' + state)
        if (!marks.length) continue
        const group = document.createElementNS(svgNamespace, 'g')
        group.setAttribute('class', 'gf-overlay-' + state)
        marks.forEach(mark => group.appendChild(mark))
        svg.appendChild(group)
      }
    }
    return svg
  }, [source, overlay])
  const pointer = React.useRef<{ id: number; x: number; y: number } | null>(null)
  const changeZoom = (viewport: HTMLDivElement, direction: number, clientX: number, clientY: number) => {
    const { box, camera, update } = latest.current
    const zoom = Math.min(32, Math.max(0.25, camera.zoom * direction))
    const [, , w, h] = adjustedView(box, camera)
    const rect = viewport.getBoundingClientRect()
    const scale = Math.min(rect.width / w, rect.height / h)
    if (!(scale > 0)) return
    const nx = (clientX - rect.left - rect.width / 2) / scale
    const ny = (clientY - rect.top - rect.height / 2) / scale
    update({ ...camera, zoom, x: camera.x + nx * (1 - camera.zoom / zoom),
      y: camera.y + ny * (1 - camera.zoom / zoom) })
  }
  React.useLayoutEffect(() => {
    const view = container.current
    if (!view || !element) return
    view.replaceChildren(element)
    const wheel = (event: WheelEvent) => {
      event.preventDefault()
      changeZoom(view, event.deltaY < 0 ? 1.15 : 1 / 1.15, event.clientX, event.clientY)
    }
    view.addEventListener('wheel', wheel, { passive: false })
    return () => { view.removeEventListener('wheel', wheel); view.replaceChildren() }
  }, [element])
  const { x, y, zoom } = camera
  React.useLayoutEffect(() => {
    if (!element) return
    element.setAttribute('viewBox', adjustedView(box, { x, y, zoom }).join(' '))
  }, [element, box, x, y, zoom])
  React.useLayoutEffect(() => {
    if (!element) return
    for (const drawing of Array.from(element.querySelectorAll('[data-layer]')))
      drawing.classList.toggle('kf-layer-hidden', camera.hidden.includes(drawing.getAttribute('data-layer') ?? '') ||
        camera.hidden.includes(drawing.getAttribute('data-layer-group') ?? ''))
  }, [element, camera.hidden])
  return <figure className="gf-graphic-frame">
    <figcaption>{title}</figcaption>
    {!element
      ? <div className="gf-graphic-missing">{source ? t('图形响应无效', 'Invalid graphic response') : empty}</div>
      : <div className="gf-graphic-canvas" ref={container} role="img" aria-label={title} tabIndex={0}
          onPointerDown={event => {
            if (event.button !== 0) return
            event.currentTarget.setPointerCapture(event.pointerId)
            pointer.current = { id: event.pointerId, x: event.clientX, y: event.clientY }
          }}
          onPointerMove={event => {
            const previous = pointer.current
            if (previous?.id !== event.pointerId) return
            const [, , width, height] = adjustedView(box, camera)
            const scale = Math.min(event.currentTarget.clientWidth / width, event.currentTarget.clientHeight / height)
            if (scale > 0) update({ ...camera, x: camera.x - (event.clientX - previous.x) / scale,
              y: camera.y - (event.clientY - previous.y) / scale })
            pointer.current = { id: event.pointerId, x: event.clientX, y: event.clientY }
          }}
          onLostPointerCapture={() => { pointer.current = null }}
          onKeyDown={event => {
            const step = box[2] / (camera.zoom * 10)
            const directions: Record<string, [number, number]> = {
              ArrowLeft: [-step, 0], ArrowRight: [step, 0], ArrowUp: [0, -step], ArrowDown: [0, step],
            }
            const offset = directions[event.key]
            if (!offset) return
            event.preventDefault()
            update({ ...camera, x: camera.x + offset[0], y: camera.y + offset[1] })
          }} />}
  </figure>
}

export type GraphicDiffPayload = SymbolGraphicDiffResult | FootprintGraphicDiffResult

export interface GraphicDiffLabels {
  compare?: string
  overlay?: string
  before?: string
  after?: string
  beforeOpacity?: string
  afterOpacity?: string
  missingBefore?: string
  missingAfter?: string
  emptyBefore?: string
  emptyAfter?: string
  unchanged?: string
  unchangedViews?: string
  textFallback?: string
}

export function GraphicDiffView({
  title,
  ariaLabel,
  data,
  loading,
  cancelling = false,
  error = '',
  errorCode,
  canvas,
  setCanvas,
  Modal,
  onCancel,
  onRetry,
  onRefreshList,
  onChangeView,
  onText,
  labels = {},
  testIdPrefix = 'git-graphic',
}: {
  title: string
  ariaLabel?: string
  data: GraphicDiffPayload | null
  loading: boolean
  cancelling?: boolean
  error?: string
  errorCode?: string
  canvas: CanvasState
  setCanvas: (value: CanvasState) => void
  Modal?: React.ComponentType<PluginModalProps>
  onCancel?: () => void
  onRetry: () => void
  onRefreshList?: () => void
  onChangeView: (view: Partial<GraphicView>) => void
  onText?: () => void
  labels?: GraphicDiffLabels
  testIdPrefix?: string
}) {
  const t = useT()
  const [expanded, setExpanded] = React.useState(false)
  if (!data) {
    return (
      <section className="gf-graphic-diff" aria-label={ariaLabel ?? title}>
        {loading
          ? (
            <div role="status">
              {t('正在读取图形…', 'Reading graphic…')}{' '}
              {onCancel && (
                <button type="button" disabled={cancelling} onClick={onCancel}>
                  {cancelling ? t('正在取消…', 'Cancelling…') : t('取消', 'Cancel')}
                </button>
              )}
            </div>
          )
          : (
            <div role="status">
              {error || t('图形读取已取消', 'Graphic read cancelled')}
              <div className="gf-graphic-tools">
                <button type="button" onClick={() => errorCode === 'stale_source' && onRefreshList ? onRefreshList() : onRetry()}>
                  {errorCode === 'stale_source' && onRefreshList ? t('刷新列表', 'Refresh list') : t('重试', 'Retry')}
                </button>
                {onText && (
                  <button type="button" onClick={onText}>{labels.textFallback ?? t('查看文本差异', 'View patch')}</button>
                )}
              </div>
            </div>
          )}
      </section>
    )
  }

  const beforeLabel = labels.before ?? t('改前', 'Before')
  const afterLabel = labels.after ?? t('改后', 'After')
  const modes = [
    ['compare', labels.compare ?? t('前后', 'Compare')],
    ['overlay', labels.overlay ?? t('叠加', 'Overlay')],
    ['before', beforeLabel],
    ['after', afterLabel],
  ] as const
  const zoom = (amount: number) => setCanvas({ ...canvas, zoom: Math.min(32, Math.max(0.25, amount)) })
  const reset = () => setCanvas({ ...canvas, x: 0, y: 0, zoom: 1 })
  const layerGroups = 'layers' in data ? [...new Set(data.layers.map(layer => layer.group))].sort() : []
  const layers = (name: string) => setCanvas({
    ...canvas,
    hidden: canvas.hidden.includes(name)
      ? canvas.hidden.filter(layer => layer !== name)
      : [...canvas.hidden, name],
  })
  const isOtherView = 'changedViews' in data && data.changedViews.length > 0
    && !data.changedViews.some(view => view.unit === data.activeUnit && view.bodyStyle === data.activeBodyStyle)

  const preview = (modal: boolean) => (
    <section
      className={'gf-graphic-diff' + (canvas.highlight ? ' highlight' : '')}
      data-testid={modal ? `${testIdPrefix}-modal-view` : `${testIdPrefix}-view`}
      aria-label={ariaLabel ?? title}
    >
      <div className="gf-graphic-tools" aria-label={t('对比模式', 'Comparison mode')}>
        {modes.map(([mode, label]) => (
          <button
            type="button"
            key={mode}
            aria-pressed={canvas.mode === mode}
            onClick={() => setCanvas({ ...canvas, mode })}
          >
            {label}
          </button>
        ))}
        {!modal && Modal && (
          <button type="button" data-testid={`${testIdPrefix}-enlarge`} onClick={() => setExpanded(true)}>
            {t('放大', 'Expand')}
          </button>
        )}
      </div>
      <div className="gf-graphic-tools">
        <button type="button" aria-label={t('缩小', 'Zoom out')} onClick={() => zoom(canvas.zoom / 1.25)}>−</button>
        <button type="button" aria-label={t('恢复 100%', 'Reset to 100%')} onClick={reset}>{Math.round(canvas.zoom * 100)}%</button>
        <button type="button" aria-label={t('放大图形', 'Zoom in')} onClick={() => zoom(canvas.zoom * 1.25)}>+</button>
        <button type="button" onClick={reset}>{t('适配', 'Fit')}</button>
        <label>
          <input
            type="checkbox"
            checked={canvas.highlight}
            onChange={event => setCanvas({ ...canvas, highlight: event.target.checked })}
          />
          {t('高亮差异', 'Highlight changes')}
        </label>
      </div>
      {canvas.mode === 'overlay' && (
        <div className="gf-overlay-controls">
          {([
            ['beforeOpacity', 'removed', labels.beforeOpacity ?? t('改前不透明度', 'Before opacity')],
            ['afterOpacity', 'added', labels.afterOpacity ?? t('改后不透明度', 'After opacity')],
          ] as const).map(([field, revision, label]) => (
            <label key={field}>
              <span className={'gf-overlay-key ' + revision}>{label}</span>
              <input
                type="range"
                min="0"
                max="100"
                step="1"
                value={canvas[field]}
                aria-label={label}
                aria-valuetext={canvas[field] + '%'}
                onChange={event => setCanvas({ ...canvas, [field]: event.currentTarget.valueAsNumber })}
              />
              <span>{canvas[field]}%</span>
            </label>
          ))}
        </div>
      )}
      {'units' in data && (data.units.length > 1 || data.bodyStyles.length > 1) && (
        <div className="gf-graphic-tools">
          {data.units.length > 1 && (
            <label>
              {t('单元', 'Unit')}{' '}
              <select
                value={data.activeUnit}
                onChange={event => onChangeView({ unit: Number(event.target.value) })}
              >
                {data.units.map(unit => (
                  <option key={unit} value={unit}>
                    {unit}{data.changedUnits.includes(unit) ? ' •' : ''}
                  </option>
                ))}
              </select>
            </label>
          )}
          {data.bodyStyles.length > 1 && (
            <label>
              {t('体样式', 'Body style')}{' '}
              <select
                value={data.activeBodyStyle}
                onChange={event => onChangeView({ unit: data.activeUnit, bodyStyle: Number(event.target.value) })}
              >
                {data.bodyStyles.map(style => (
                  <option key={style.id} value={style.id}>
                    {style.name || style.id}{data.changedViews.some(view => view.unit === data.activeUnit && view.bodyStyle === style.id) ? ' •' : ''}
                  </option>
                ))}
              </select>
            </label>
          )}
        </div>
      )}
      {layerGroups.length > 0 && (
        <details className="gf-graphic-layers">
          <summary>{t('图层', 'Layers')}</summary>
          <div className="gf-graphic-tools">
            {layerGroups.map(layer => (
              <label key={layer}>
                <input type="checkbox" checked={!canvas.hidden.includes(layer)} onChange={() => layers(layer)} />
                {layer}
              </label>
            ))}
          </div>
          {'layers' in data && data.layers.some(layer => layer.id !== layer.group) && (
            <div className="gf-graphic-tools">
              {data.layers.filter(layer => layer.id !== layer.group).map(layer => (
                <label key={layer.id}>
                  <input
                    type="checkbox"
                    checked={!canvas.hidden.includes(layer.group) && !canvas.hidden.includes(layer.id)}
                    disabled={canvas.hidden.includes(layer.group)}
                    onChange={() => layers(layer.id)}
                  />
                  {layer.id}
                </label>
              ))}
            </div>
          )}
        </details>
      )}
      {loading && onCancel && (
        <div role="status">
          {t('正在读取视图…', 'Reading view…')}
          <button type="button" onClick={onCancel}>{t('取消', 'Cancel')}</button>
        </div>
      )}
      <div
        className={'gf-graphic-frames ' + canvas.mode}
        data-mode={canvas.mode}
        style={canvas.mode === 'overlay'
          ? { '--gf-before-opacity': canvas.beforeOpacity / 100, '--gf-after-opacity': canvas.afterOpacity / 100 } as React.CSSProperties
          : undefined}
      >
        {(canvas.mode === 'compare' || canvas.mode === 'before') && (
          <GraphicCanvas
            key="before"
            title={beforeLabel}
            source={data.beforeSvg}
            box={data.viewBox}
            camera={canvas}
            update={setCanvas}
            empty={data.resolvedBefore
              ? (labels.missingBefore ?? t('改前缺少此单元或样式', 'View absent before'))
              : (labels.emptyBefore ?? t('新增对象', 'New object'))}
          />
        )}
        {(canvas.mode === 'compare' || canvas.mode === 'after') && (
          <GraphicCanvas
            key="after"
            title={afterLabel}
            source={data.afterSvg}
            box={data.viewBox}
            camera={canvas}
            update={setCanvas}
            empty={data.resolvedAfter
              ? (labels.missingAfter ?? t('改后缺少此单元或样式', 'View absent after'))
              : (labels.emptyAfter ?? t('对象已删除', 'Object deleted'))}
          />
        )}
        {canvas.mode === 'overlay' && (
          <GraphicCanvas
            key="overlay"
            overlay
            title={labels.overlay ?? t('叠加图', 'Overlay')}
            source={data.overlaySvg}
            box={data.viewBox}
            camera={canvas}
            update={setCanvas}
            empty=""
          />
        )}
      </div>
      {(!data.summary.graphicsChanged || isOtherView) && data.changeKind === 'modified' && (
        <div className="gf-git-muted">
          {isOtherView && 'changedViews' in data
            ? (labels.unchangedViews ?? t('当前图面无变化。变更视图：', 'Current view unchanged. Changed views: '))
              + data.changedViews.map(view => view.unit + '/' + view.bodyStyle).join(', ')
            : (labels.unchanged ?? t('当前图面无变化', 'Current view unchanged'))}
        </div>
      )}
      {data.summary.pinsChanged > 0 && (
        <span className="gf-git-muted">{t('引脚变更 {n}', '{n} pin changes', { n: data.summary.pinsChanged })}</span>
      )}
      {data.summary.properties.length + data.summary.metadata.length > 0 && (
        <dl className="gf-graphic-properties">
          {[...data.summary.properties, ...data.summary.metadata].map((field, index) => (
            <React.Fragment key={index}>
              <dt>{field.name}</dt>
              <dd>{field.before ?? '∅'} → {field.after ?? '∅'}</dd>
            </React.Fragment>
          ))}
        </dl>
      )}
      {!modal && onText && (
        <button type="button" className="gf-git-link-button" onClick={onText}>
          {labels.textFallback ?? t('查看文本差异', 'View patch')}
        </button>
      )}
    </section>
  )

  return (
    <>
      {preview(false)}
      {expanded && Modal && (
        <Modal title={title} className="gf-graphic-lightbox" onClose={() => setExpanded(false)}>
          {preview(true)}
        </Modal>
      )}
    </>
  )
}

export function GraphicDiffViewer({ model, item, Modal, onText }: {
  model: GitGraphicModel; item: GraphicItem; Modal?: React.ComponentType<PluginModalProps>; onText: () => void
}) {
  const state = React.useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  const { diff, canvas } = state
  const title = item.library ? item.library + ': ' + item.name : item.name
  return (
    <GraphicDiffView
      title={title}
      ariaLabel={item.name}
      data={diff.data}
      loading={diff.phase === 'loading'}
      cancelling={diff.cancelling}
      error={diff.error}
      errorCode={diff.code}
      canvas={canvas}
      setCanvas={model.setCanvas}
      Modal={Modal}
      onCancel={model.cancelSelection}
      onRetry={() => diff.code === 'stale_source' ? model.sync(true) : model.select(item)}
      onRefreshList={() => model.sync(true)}
      onChangeView={view => model.changeView(view)}
      onText={onText}
    />
  )
}
