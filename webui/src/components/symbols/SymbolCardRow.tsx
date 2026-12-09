import { useTranslation } from 'react-i18next'
import { footprintView, modelIsUsable } from '../../lib/footprintStatus.ts'
import { typeColorOf, typeLabelOf } from '../../lib/typeMetadata.ts'
import { isSelected } from '../../editing/selection-model.ts'
import { PluginSlot } from '../PluginSlot.tsx'
import Icon from '../../ui/Icon.tsx'

import type { SymbolRow } from '../../models/symbol-response.ts'
import type { TableProps } from './table-types.ts'

type Props = Pick<TableProps, 'selection' | 'pendingCutIds' | 'typeMap' | 'hasLibraryFilter' | 'libraryNames' | 'workspaceId'> & {
  s: SymbolRow
  index: number
  showAccessory: boolean
  selectFromEvent(event: React.MouseEvent, row: SymbolRow, index: number): void
  openContextMenu(event: React.MouseEvent, row: SymbolRow, index: number): void
  handleRowKeyDown(event: React.KeyboardEvent, row: SymbolRow, index: number): void
}

export default function SymbolCardRow({ s, index, selection, pendingCutIds, typeMap, hasLibraryFilter, libraryNames, workspaceId, showAccessory, selectFromEvent, openContextMenu, handleRowKeyDown }: Props) {
  const { t } = useTranslation()
  const fp = footprintView(s)
  const hasModel = modelIsUsable(s)
  const exempt = s.footprint_exempt === true
  const status = exempt
    ? { cls: 'ok', key: 'symbolStatus.exempt', dataStatus: 'exempt' }
    : !fp.available
      ? { cls: fp.tone === 'ok' ? 'warn' : fp.tone, key: fp.labelKey, dataStatus: fp.status }
      : hasModel
        ? { cls: 'ok', key: 'symbolStatus.ok', dataStatus: fp.status }
        : { cls: 'warn', key: 'symbolStatus.noModel', dataStatus: fp.status }
  const reason = !exempt && fp.reasonKey ? ` (${t(fp.reasonKey)})` : ''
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
    <div className={`symbol-card${stateClass}`}
      role="button" tabIndex={0}
      title={pendingCut ? t('topbar.movePending') : undefined}
      aria-pressed={selected}
      data-symbol-id={s.id}
      onClick={(event) => selectFromEvent(event, s, index)}
      onContextMenu={(event) => openContextMenu(event, s, index)}
      onKeyDown={(event) => handleRowKeyDown(event, s, index)}>
      <span className={`symbol-status ${status.cls === 'bad' ? 'bad' : status.cls}`}
        data-testid={`symbol-status-${s.id}`}
        data-status={status.dataStatus}
        title={`${t(status.key)}${reason}`} />
      <div className="symbol-main">
        <div className="symbol-name">{s.name}</div>
        <div className="symbol-sub">
          {s.pins ? <span className="symbol-meta">{s.pins}p</span> : null}
          {s.mpn ? <span className="symbol-meta symbol-mpn">{s.mpn}</span> : null}
          {!hasLibraryFilter ? (
            <span className="symbol-source" title={s.library_id || ''}>
              {libraryNames?.[s.library_id || ''] || s.library_id || '—'}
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
