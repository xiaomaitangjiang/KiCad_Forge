import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'

import type { TableProps } from './table-types.ts'

const SKELETON_ROWS = [0, 1, 2, 3, 4, 5]

type Props = Pick<TableProps, 'error' | 'loading' | 'onRetry' | 'filter' | 'issueFilter' | 'hasLibraryFilter' | 'search' | 'onOpenSettings' | 'onClearFilters' | 'onClearSearch'> & { listClasses: string; showAccessory: boolean; renderSkeleton(key: React.Key): React.ReactNode }

export default function SymbolTableEmptyState({ error, loading, onRetry, filter, issueFilter, hasLibraryFilter, search, onOpenSettings, onClearFilters, onClearSearch, listClasses, showAccessory, renderSkeleton }: Props) {
  const { t } = useTranslation()
  if (error) {
    return (
          <div className="empty-state">
            <p className="empty-state-title">{t('app.loadFailed')}</p>
            <p className="empty-state-hint">{error.message || String(error)}</p>
            {onRetry ? (
              <div className="empty-state-actions">
                <button type="button" className="btn" onClick={onRetry}>{t('app.retryLoad')}</button>
              </div>
            ) : null}
          </div>
    )
  }

  if (loading) {
    return (
          <div className={listClasses} role="status" aria-label={t('app.loadingSymbols')}>
            <div className="symbol-list-head">
              <span title={t('symbolStatus.legendTooltip')}>
                <span className="symbol-status-head-dot" aria-hidden="true" />
              </span>
              <span>{t('app.columnName')}</span>
              <span className="symbol-col-fp">{t('app.columnFootprint')}</span>
              <span className="symbol-col-type">{t('app.columnType')}</span>
              {showAccessory ? <span>{t('app.columnRelation')}</span> : null}
            </div>
            {SKELETON_ROWS.map(renderSkeleton)}
          </div>
    )
  }

  {
    const hasFilters = Boolean(filter || issueFilter || hasLibraryFilter)
    const hasSearch = Boolean(search && search.trim())
    const isFilteredEmpty = hasFilters || hasSearch
    const heading = issueFilter
      ? t('toast.noIssues')
      : (isFilteredEmpty ? t('app.noFilterMatch') : t('app.noSymbols'))
    const hint = issueFilter
      ? ''
      : (isFilteredEmpty ? t('app.noFilterMatchHint') : t('app.noSymbolsHint'))
    return (
          <div className="empty-state">
            <div className="icon"><Icon name="issue" size={36} strokeWidth={1.25} /></div>
            <p className="empty-state-title">{heading}</p>
            {hint ? <p className="empty-state-hint">{hint}</p> : null}
            <div className="empty-state-actions">
              {!isFilteredEmpty && onOpenSettings ? (
                <button type="button" className="btn-primary empty-state-btn" onClick={onOpenSettings}>
                  {t('app.openSettings')}
                </button>
              ) : null}
              {hasFilters && onClearFilters ? (
                <button type="button" className="btn empty-state-btn" onClick={onClearFilters}>
                  {t('toolbar.clearAllFilters')}
                </button>
              ) : null}
              {hasSearch && onClearSearch ? (
                <button type="button" className="btn empty-state-btn" onClick={onClearSearch}>
                  {t('toolbar.clearSearch')}
                </button>
              ) : null}
            </div>
          </div>
    )
  }

}
