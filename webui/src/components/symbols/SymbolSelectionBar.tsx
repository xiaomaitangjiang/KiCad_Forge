import { useState } from 'react'
import { useTranslation } from 'react-i18next'
import { editingRuntime } from '../../editing/runtime.ts'
import { reasonLabel } from '../../editing/reasons.ts'
import { shortcutLabel } from '../../editing/command-service.ts'

import type { TableProps } from './table-types.ts'

type Props = Pick<TableProps, 'selection' | 'onClearSelection' | 'onCommandResult'> & { total: number }

export default function SymbolSelectionBar({ selection, onClearSelection, onCommandResult, total }: Props) {
  const { t } = useTranslation()
  const [, setBarTick] = useState(0)
  const barFrozen = selection?.ids?.length ? editingRuntime.freeze('objects') : null
  const barStates: Record<string, { disabled: boolean; reason?: string }> | null = barFrozen ? editingRuntime.getStates(barFrozen) : null

  function runBarCommand(commandId: string) {
    if (!barFrozen) return
    editingRuntime.execute(commandId, barFrozen).then((result) => {
      onCommandResult?.(result)
      setBarTick(value => value + 1)
    })
  }
  return (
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
  )
}
