import * as React from 'react'
import type { PluginModalProps } from '@kiforge/plugin-sdk'
import { GraphicDiffViewer } from './GraphicDiffViewer'
import type { GitGraphicModel, GraphicItem } from './graphic-model'
import { useT } from './i18n'

const glyphs = { A: '+', M: '~', D: '−', R: 'R' }

export function ChangedItemsList({ model, Modal, onText, onSummary }: {
  model: GitGraphicModel
  Modal?: React.ComponentType<PluginModalProps>
  onText: (item: GraphicItem) => void
  onSummary: () => void
}) {
  const t = useT()
  const state = React.useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  const { items, selected, kind, search, filter } = state
  const all = items.data?.items ?? []
  const visible = all.filter(item =>
    (kind === 'all' || item.kind === kind) &&
    (!filter || item.file.path === filter || item.file.old_path === filter) &&
    (!search || (item.name + ' ' + item.library).toLocaleLowerCase().includes(search.trim().toLocaleLowerCase())))
  const text = (item: GraphicItem) => {
    if (items.data?.comparison.scope === 'worktree') model.openPatch(item.file)
    else onText(item)
  }
  return <div className="gf-graphic-items" data-testid="git-graphic-items">
    <div className="gf-graphic-tools">
      <select aria-label={t('对象类型', 'Object type')} value={kind}
        onChange={event => model.setKind(event.target.value as typeof kind)}>
        <option value="all">{t('全部', 'All')}</option>
        <option value="symbol">{t('符号', 'Symbols')} {all.filter(item => item.kind === 'symbol').length}</option>
        <option value="footprint">{t('封装', 'Footprints')} {all.filter(item => item.kind === 'footprint').length}</option>
      </select>
      <input className="gf-graphic-search" type="search" value={search}
        aria-label={t('搜索变更对象', 'Search changed objects')} placeholder={t('搜索对象', 'Search objects')}
        onChange={event => model.setSearch(event.target.value)} />
      <button type="button" disabled={items.phase === 'loading'} onClick={() => model.sync(true)}>{t('刷新', 'Refresh')}</button>
    </div>
    {filter && <button type="button" className="gf-graphic-file-filter" title={filter} onClick={() => model.setFilter('')}>
      {filter} ×</button>}
    {items.phase === 'loading' && <div role="status">{t('正在读取变更…', 'Reading changes…')}{' '}
      <button type="button" disabled={items.cancelling} onClick={model.cancelItems}>
        {items.cancelling ? t('正在取消…', 'Cancelling…') : t('取消', 'Cancel')}</button></div>}
    {(items.phase === 'error' || items.phase === 'cancelled') && <div role="status">
      {items.error || t('读取已取消', 'Read cancelled')}{' '}
      <button type="button" onClick={() => model.sync(true)}>{t('重试', 'Retry')}</button>{' '}
      <button type="button" onClick={onSummary}>{t('文本差异', 'Text diff')}</button>
    </div>}
    {items.data?.truncated && <div role="status">{t('列表已截断', 'Changed object list was truncated')}</div>}
    {items.data && items.data.file_warnings.length > 0 && <details>
      <summary>{t('文件读取告警', 'File warnings')} ({items.data.file_warnings.length})</summary>
      <ul>{items.data.file_warnings.map((warning, index) => <li key={index}>{warning.path} · {warning.error}</li>)}</ul>
      <button type="button" onClick={onSummary}>{t('文本差异', 'Text diff')}</button>
    </details>}
    {items.phase === 'ready' && visible.length === 0 &&
      <div className="gf-git-empty">{t('没有匹配的变更对象', 'No matching changed objects')}</div>}
    <ul className="gf-graphic-item-list">
      {visible.map(item => <li key={item.id}>
        <button type="button" aria-pressed={selected === item} title={item.file.path} onClick={() => model.select(item)}>
          <span className={'gf-git-file-status status-' + item.status}>{glyphs[item.status]}</span>
          <span className="gf-git-tag">{item.kind === 'symbol' ? t('符号', 'Symbol') : t('封装', 'Footprint')}</span>
          <span>{item.library ? item.library + ': ' : ''}{item.name}</span>
          {item.inherited_from && <small>{t('继承自 {name}', 'Inherited from {name}', { name: item.inherited_from })}</small>}
          {!item.inherited_from && item.summary?.graphics_changed &&
            <small>{t('图形', 'Graphics')}</small>}
        </button>
      </li>)}
    </ul>
    {selected && <GraphicDiffViewer key={selected.id} model={model} item={selected} Modal={Modal}
      onText={() => text(selected)} />}
    {state.patch.phase !== 'idle' && <section className="gf-git-file-patch">
      <div className="gf-graphic-tools">
        <strong>{t('文件差异', 'File patch')}</strong>
        <button type="button" onClick={model.clearPatch}>{t('关闭', 'Close')}</button>
      </div>
      {state.patch.phase === 'loading' && <div role="status">{t('正在读取文件差异…', 'Reading patch…')}</div>}
      {state.patch.error && <div role="status">{state.patch.error}{' '}
        <button type="button" onClick={onSummary}>{t('查看文本摘要', 'View text summary')}</button></div>}
      {state.patch.data?.binary ? <p>{t('二进制文件', 'Binary file')}</p>
        : state.patch.data && <pre className="gf-git-patch" data-testid="git-worktree-file-patch">{state.patch.data.patch}</pre>}
    </section>}
  </div>
}
