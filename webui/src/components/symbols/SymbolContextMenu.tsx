import { useTranslation } from 'react-i18next'
import { editingRuntime } from '../../editing/runtime.ts'
import { reasonLabel } from '../../editing/reasons.ts'
import { shortcutLabel } from '../../editing/command-service.ts'
import { PluginEntries } from '../PluginSlot.tsx'

import type { SymbolRow } from '../../models/symbol-response.ts'
import type { TableProps } from './table-types.ts'

export interface Menu { frozen: ReturnType<typeof editingRuntime.freeze>; symbol: SymbolRow | null; x: number; y: number }
interface EditItem { id: string; label: string; history?: 'undoLabel' | 'redoLabel' }

const EDIT_ITEMS: EditItem[] = [
  { id: 'copy', label: 'copy' },
  { id: 'cut', label: 'cut' },
  { id: 'paste', label: 'paste' },
  { id: 'selectAll', label: 'selectAll' },
  { id: 'undo', label: 'undo', history: 'undoLabel' },
  { id: 'redo', label: 'redo', history: 'redoLabel' },
]

type Props = Pick<TableProps, 'selection' | 'onClearSelection' | 'workspaceId' | 'onCommandResult'> & { menu: Menu; menuRef: React.RefObject<HTMLDivElement | null>; close(): void; hasEntries: boolean }

export default function SymbolContextMenu({ selection, onClearSelection, workspaceId, onCommandResult, menu, menuRef, close, hasEntries }: Props) {
  const { t } = useTranslation()
  function runMenuCommand(commandId: string) {
    const frozen = menu?.frozen
    close()
    if (!frozen) return
    editingRuntime.execute(commandId, frozen).then((result) => onCommandResult?.(result))
  }

  function itemState(commandId: string) {
    return menu?.frozen ? editingRuntime.getState(commandId, menu.frozen) : { disabled: true, reason: undefined }
  }

  function itemLabel(item: EditItem) {
    if (item.history) {
      const action = menu?.frozen?.objects?.history?.[item.history]
      if (action) return t(item.id === 'undo' ? 'topbar.undoWith' : 'topbar.redoWith', { action })
    }
    return t(`topbar.${item.label}`)
  }

  function itemTitle(item: EditItem) {
    const state = itemState(item.id)
    return state.disabled ? (reasonLabel(state.reason, t) || '') : ''
  }
  return (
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
          onClick={() => { close(); onClearSelection?.() }}>
          <span>{t('app.clearSelection')}</span>
        </button>
      )}
      {menu.symbol && hasEntries && <div className="context-menu-separator" role="separator" />}
      {menu.symbol && hasEntries && (
        <PluginEntries slot="contextmenu.item"
          ownerProps={{ workspaceId: workspaceId || null, targetKind: 'symbol', target: menu.symbol, symbolId: menu.symbol.id }} />
      )}
    </div>
  )
}
