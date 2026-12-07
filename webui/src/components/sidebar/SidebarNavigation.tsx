import { useTranslation } from 'react-i18next'
import Icon from '../../ui/Icon.tsx'
import { formatNumber } from '../../lib/format.ts'

/// 工作空间视图内的筛选导航：全部 / 问题 / 匹配。
/// 这里只发起意图 —— 查询、筛选与选中怎么变都由 App 的 handler 决定；
/// 徽标只显示计数，activeAll / activeIssues 是 App 传下来的高亮状态。
interface Props {
  activeAll?: boolean
  activeIssues?: boolean
  allCount: string | number
  allCountTitle?: string
  allCountLabel?: string
  issuesCount: number
  matchesCount: number
  onSelectAll?(): void
  onSelectIssues?(): void
  onAutoMatch?(): void
}

export default function SidebarNavigation({
  activeAll, activeIssues, allCount, allCountTitle, allCountLabel, issuesCount, matchesCount,
  onSelectAll, onSelectIssues, onAutoMatch,
}: Props) {
  const { t, i18n } = useTranslation()
  const allCountDisplay = formatNumber(allCount, i18n.language)
  const issuesDisplay = formatNumber(issuesCount, i18n.language)
  const matchesDisplay = formatNumber(matchesCount, i18n.language)

  return (
    <div className="section sidebar-navigation">
      <button type="button" className={`nav-item${activeAll ? ' active' : ''}`}
        aria-current={activeAll ? 'page' : undefined}
        onClick={() => onSelectAll?.()}>
        <Icon name="allSymbols" size={14} />
        <span className="nav-item-label">{t('sidebar.allSymbols')}</span>
        <span className="badge" data-testid="sidebar-all-symbols-count"
          title={allCountTitle || undefined} aria-label={allCountLabel || undefined}>{allCountDisplay}</span>
      </button>
      <button type="button" className={`nav-item${activeIssues ? ' active' : ''}`}
        aria-pressed={activeIssues}
        onClick={() => onSelectIssues?.()}>
        <Icon name="issue" size={14} />
        <span className="nav-item-label">{t('sidebar.issues')}</span>
        <span className={`badge${issuesCount > 0 ? ' badge-warn' : ''}`}>{issuesDisplay}</span>
      </button>
      <button type="button" className="nav-item" onClick={() => onAutoMatch?.()}>
        <Icon name="link" size={14} />
        <span className="nav-item-label">{t('sidebar.match')}</span>
        <span className="badge">{matchesDisplay}</span>
      </button>
    </div>
  )
}
