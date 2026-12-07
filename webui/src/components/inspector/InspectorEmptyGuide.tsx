import { useTranslation } from 'react-i18next'
import { editingRuntime } from '../../editing/runtime.ts'
import { shortcutLabel } from '../../editing/command-service.ts'

const SHORTCUT_ITEMS = [
  { id: 'copy', key: 'topbar.copy' },
  { id: 'cut', key: 'topbar.cut' },
  { id: 'paste', key: 'topbar.paste' },
  { id: 'selectAll', key: 'topbar.selectAll' },
  { id: 'undo', key: 'topbar.undo' },
]

export default function InspectorEmptyGuide() {
  const { t } = useTranslation()
    const platform = editingRuntime.platform()
    return (
      <div className="inspector">
        <div className="inspector-empty inspector-empty-guide" data-testid="inspector-empty">
          <div className="inspector-empty-block">
            <strong className="inspector-empty-title">{t('inspector.emptyTitle')}</strong>
            <p className="inspector-empty-desc">{t('inspector.emptySelectionHint')}</p>
          </div>

          <div className="inspector-empty-block">
            <h5>{t('inspector.statusLegend')}</h5>
            <div className="inspector-legend">
              <span className="symbol-status ok" aria-hidden="true" />
              <span>{t('symbolStatus.legendOk')}</span>
              <span className="symbol-status warn" aria-hidden="true" />
              <span>{t('symbolStatus.legendWarn')}</span>
              <span className="symbol-status bad" aria-hidden="true" />
              <span>{t('symbolStatus.legendBad')}</span>
            </div>
          </div>

          <div className="inspector-empty-block">
            <h5>{t('inspector.shortcutsTitle')}</h5>
            <div className="inspector-shortcuts">
              {SHORTCUT_ITEMS.map((item) => (
                <div key={item.id} className="inspector-shortcut-row">
                  <span>{t(item.key)}</span>
                  <kbd className="kf-kbd">{shortcutLabel(item.id, platform)}</kbd>
                </div>
              ))}
            </div>
          </div>
        </div>
      </div>
    )
  }
