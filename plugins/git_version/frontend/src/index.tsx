import * as React from 'react'
import { definePlugin, sidebarPanel } from '@kiforge/plugin-sdk'
import type { PluginModalProps, TaskSnapshot } from '@kiforge/plugin-sdk'
import { createGitModel, componentBase, HISTORY_MAX_COMMITS } from './model'
import type {
  GitCommitFile, GitFileSelection, GitModel, GitResource, GitSnapshot, GitStatusResult,
} from './model'
import { GRAPH_RAIL_WIDTH, groupRefs, laneCenter, layoutGraph, localBranches, matchCommits } from './graph'
import { useLanguage, useT } from './i18n'
import { describeTaskOutcome, summarizeDefaultModeError } from './task-outcome'
import type { TaskVerificationActionId } from './task-outcome'
import type { GraphRow } from './graph'
import { ChangedItemsList } from './ChangedItemsList'
import { ConflictResolver } from './ConflictResolver'
import { isGraphicPath } from './graphic-model'
import './style.css'

const LANE_COLORS = [0, 1, 2, 3, 4, 5].map((lane) => `var(--gf-lane-${lane})`)
const laneColor = (lane: number) => LANE_COLORS[Math.abs(lane) % LANE_COLORS.length]
const GraphicModal = React.createContext<React.ComponentType<PluginModalProps> | undefined>(undefined)
const noGraphicSubscription = () => () => {}
const noGraphicSnapshot = () => null

const shortOid = (oid: string) => oid.slice(0, 7)

function shortDate(value: string): string {
  if (!value) return ''
  const date = new Date(value)
  if (Number.isNaN(date.getTime())) return value
  return `${date.getMonth() + 1}/${date.getDate()} ${String(date.getHours()).padStart(2, '0')}:${String(date.getMinutes()).padStart(2, '0')}`
}

function statusToken(status?: string): string {
  const raw = (status || '').trim()
  if (raw === '??' || raw === 'U' || raw === '?') return 'untracked'
  return raw.replace(/[^A-Za-z]/g, '') || 'unknown'
}
const statusGlyph = (status?: string) => (status || '?').trim().slice(0, 2) || '?'

const useGitSnapshot = (model: GitModel) =>
  React.useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)

function ErrorBar({ message, onRetry, testid }: {
  message: string
  onRetry?: () => void
  testid?: string
}) {
  const t = useT()
  return (
    <div className="gf-git-error" data-testid={testid} role="alert">
      <span className="gf-git-error-text">{message}</span>
      {onRetry && <button type="button" className="gf-git-retry" onClick={onRetry}>{t('重试', 'Retry')}</button>}
    </div>
  )
}

/** Local cancellation stays distinct from an error and offers an in-place retry. */
function CancelledBar({ message, onRetry, testid }: {
  message: string
  onRetry: () => void
  testid?: string
}) {
  const t = useT()
  return (
    <div className="gf-git-cancelled" data-testid={testid} role="status">
      <span className="gf-git-cancelled-text">{message}</span>
      <button type="button" className="gf-git-retry" onClick={onRetry}>{t('重新读取', 'Reload')}</button>
    </div>
  )
}

function RefBadge({ ref }: { ref: { name: string; kind: string; is_head: boolean } }) {
  const label = ref.is_head ? (ref.name === 'HEAD' ? 'HEAD' : `HEAD → ${ref.name}`) : ref.name
  return (
    <span
      className={`gf-git-ref kind-${ref.kind}${ref.is_head ? ' head' : ''}`}
      title={label}
    >{label}</span>
  )
}

function GraphCell({ row, laneCount, railWidth }: {
  row: GraphRow
  laneCount: number
  railWidth: number
}) {
  const x = (lane: number) => laneCenter(lane, laneCount)
  const nodeX = x(row.lane)
  const nodeColor = laneColor(row.lane)
  const middle = 29
  const bottom = 58
  return (
    <div className="gf-git-graph-viewport" aria-hidden="true">
      <div className="gf-git-graph-track" style={{ width: railWidth }}>
        <svg className="gf-git-graph-cell" width={railWidth} height="58"
          viewBox={`0 0 ${railWidth} 58`} focusable="false">
          {row.passThrough.map((edge) => (
            <line key={`pass-${edge.lane}`} x1={x(edge.lane)} y1={0} x2={x(edge.lane)} y2={bottom}
              stroke={laneColor(edge.lane)} className="gf-git-edge" />
          ))}
          <line x1={nodeX} y1={0} x2={nodeX} y2={middle} stroke={nodeColor} className="gf-git-edge" />
          {row.parents.map((parent) => {
            const parentX = x(parent.lane)
            const path = parent.lane === row.lane
              ? `M ${nodeX} ${middle} L ${parentX} ${bottom}`
              : `M ${nodeX} ${middle} C ${nodeX} ${middle + 12}, ${parentX} ${bottom - 12}, ${parentX} ${bottom}`
            return (
              <path key={`parent-${parent.lane}-${parent.oid}`} d={path}
                stroke={laneColor(parent.lane)}
                className={`gf-git-edge${parent.continuation ? ' continuation' : ''}`}
                strokeDasharray={parent.continuation ? '3 3' : undefined} />
            )
          })}
          {row.parents.filter((parent) => parent.continuation).map((parent) => (
            <circle key={`continuation-${parent.lane}`} cx={x(parent.lane)} cy={bottom - 4} r={2}
              fill={laneColor(parent.lane)} className="gf-git-continuation-mark" />
          ))}
          <circle cx={nodeX} cy={middle} r={row.merge ? 4.5 : 5}
            fill={row.merge ? 'var(--panel)' : nodeColor} stroke={nodeColor} strokeWidth={2}
            className={`gf-git-node${row.merge ? ' merge' : ''}`} />
        </svg>
      </div>
    </div>
  )
}

function hasActiveConflict(snapshot: GitSnapshot): boolean {
  const repo = snapshot.status.data
  if (!repo || repo.initialized === false) return false
  return repo.in_merge === true
    || repo.in_rebase === true
    || (repo.conflict_files?.length ?? 0) > 0
    || (snapshot.conflicts.data?.items?.length ?? 0) > 0
}

function defaultModeStatusBadge(repo: GitStatusResult, inConflict: boolean, t: ReturnType<typeof useT>): {
  cls: string; text: string
} {
  const files = repo.files ?? []
  if (inConflict) return { cls: 'dirty', text: t('需要处理冲突', 'Conflict to resolve') }
  if ((repo.remotes?.length ?? 0) === 0) return { cls: 'muted', text: t('未绑定远程仓库', 'No remote linked') }
  if (files.length > 0) return { cls: 'dirty', text: t('有 {n} 处改动', '{n} changed', { n: files.length }) }
  if (Number(repo.behind) > 0) return { cls: 'dirty', text: t('云端有更新', 'Updates available') }
  if (Number(repo.ahead) > 0) return { cls: 'clean', text: t('待推送更新', 'Ready to push') }
  return { cls: 'clean', text: t('已是最新', 'Up to date') }
}

function RepoHeader({ model, snapshot, inConflict }: {
  model: GitModel
  snapshot: GitSnapshot
  inConflict: boolean
}) {
  const t = useT()
  const repo: GitStatusResult | null = snapshot.status.data
  const files = repo?.files ?? []
  const isDeveloper = snapshot.config.developerMode
  const [showBindRemote, setShowBindRemote] = React.useState(false)
  const [bindRemoteUrl, setBindRemoteUrl] = React.useState('')
  const [showNewBranch, setShowNewBranch] = React.useState(false)
  const [newBranchName, setNewBranchName] = React.useState('')
  const [showRemoteMgr, setShowRemoteMgr] = React.useState(false)
  const [devRemoteName, setDevRemoteName] = React.useState(snapshot.config.defaultRemote || 'origin')
  const [devRemoteUrl, setDevRemoteUrl] = React.useState('')

  React.useEffect(() => {
    setShowBindRemote(false)
    setShowNewBranch(false)
    setShowRemoteMgr(false)
  }, [snapshot.target])

  React.useEffect(() => {
    if (isDeveloper && repo?.initialized && snapshot.branches.phase === 'idle') {
      model.loadBranches()
    }
  }, [isDeveloper, repo?.initialized, snapshot.target, snapshot.branches.phase, model])

  const remotes = repo?.remotes ?? []
  const localBranchList = snapshot.branches.data?.branches ?? []
  const branchOptions = localBranchList.length
    ? localBranchList.map((entry) => entry.name)
    : (repo?.branch && repo.branch !== '(detached)' ? [repo.branch] : [])
  const badge = repo?.initialized
    ? (isDeveloper
        ? {
            cls: files.length ? 'dirty' : 'clean',
            text: files.length ? t('{n} 项更改', '{n} changed', { n: files.length }) : t('工作区干净', 'Clean working tree'),
          }
        : defaultModeStatusBadge(repo, inConflict, t))
    : null

  return (
    <header className="gf-git-repo">
      <label className="gf-git-repo-select">
        <span className="gf-git-visually-hidden">{t('元件库 / 仓库', 'Library / repository')}</span>
        <select
          className="kf-select"
          data-testid="git-target"
          aria-label={t('元件库 / 仓库', 'Library / repository')}
          value={snapshot.target}
          onChange={(event) => model.setTarget(event.target.value)}
        >
          {!snapshot.libraries.length && <option value="">{t('（暂无元件库）', '(no libraries)')}</option>}
          {snapshot.libraries.map((library) => (
            <option key={library.id} value={componentBase(library)}>
              {library.name || library.id}
            </option>
          ))}
        </select>
      </label>

      <div className="gf-git-repo-meta">
        {repo?.initialized && isDeveloper && (
          <>
            {branchOptions.length > 0 ? (
              <>
                <select
                  className="kf-select gf-git-branch-select"
                  data-testid="git-branch-select"
                  aria-label={t('当前分支', 'Current branch')}
                  title={t('切换分支', 'Switch branch')}
                  disabled={snapshot.busy || snapshot.running || inConflict}
                  value={repo.branch || ''}
                  onChange={(event) => {
                    const nextBranch = event.target.value
                    if (nextBranch && nextBranch !== repo.branch) {
                      void model.runBranch({ op: 'checkout', name: nextBranch })
                    }
                  }}
                >
                  {branchOptions.map((name) => (
                    <option key={name} value={name}>{name}</option>
                  ))}
                </select>
                <span className="gf-git-branch gf-git-visually-hidden" data-testid="git-branch">
                  {repo.branch || 'main'}
                </span>
              </>
            ) : (
              <span className="gf-git-branch" data-testid="git-branch" title={t('当前分支', 'Current branch')}>
                ⑂ {repo.branch || 'main'}
              </span>
            )}
            <button
              type="button"
              className="gf-git-mini-btn"
              data-testid="git-branch-new"
              aria-label={t('新建分支', 'New branch')}
              title={t('新建分支', 'New branch')}
              disabled={snapshot.busy || snapshot.running || inConflict}
              onClick={() => setShowNewBranch((prev) => !prev)}
            >
              +
            </button>
            <button
              type="button"
              className="gf-git-mini-btn"
              data-testid="git-remote-manage"
              aria-label={t('管理远程', 'Manage remotes')}
              title={t('管理远程仓库', 'Manage remotes')}
              disabled={snapshot.busy || snapshot.running}
              onClick={() => setShowRemoteMgr((prev) => !prev)}
            >
              {t('远程', 'Remote')}
            </button>
          </>
        )}

        {repo?.initialized && badge && (
          <span className={`gf-git-badge ${badge.cls}`} data-testid="git-workspace-state">
            {badge.text}
          </span>
        )}
        {repo && repo.initialized === false && (
          <span className="gf-git-badge muted" data-testid="git-workspace-state">{t('未初始化', 'Not initialized')}</span>
        )}
        {repo?.initialized && !isDeveloper && remotes.length === 0 && (
          <button
            type="button"
            className="gf-git-link-button"
            data-testid="git-bind-remote-open"
            onClick={() => setShowBindRemote((prev) => !prev)}
          >
            {t('绑定远程仓库', 'Link remote')}
          </button>
        )}
        {isDeveloper && Number(repo?.ahead) > 0 && <span className="gf-git-ahead" title={t('领先远程提交', 'Ahead of remote')}>↑{repo?.ahead}</span>}
        {isDeveloper && Number(repo?.behind) > 0 && <span className="gf-git-behind" title={t('落后远程提交', 'Behind remote')}>↓{repo?.behind}</span>}
        {snapshot.status.phase === 'loading' && <span className="gf-git-muted">{t('读取中…', 'Loading…')}</span>}
      </div>

      {!isDeveloper && repo?.initialized && remotes.length === 0 && showBindRemote && (
        <div className="gf-git-inline-form" data-testid="git-bind-remote-form">
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-bind-remote-url"
            aria-label={t('远程仓库地址', 'Remote repository URL')}
            placeholder={t('输入远程仓库地址', 'Enter remote repository URL')}
            value={bindRemoteUrl}
            disabled={snapshot.busy}
            onChange={(event) => setBindRemoteUrl(event.target.value)}
          />
          <button
            type="button"
            className="gf-git-mini-btn"
            data-testid="git-bind-remote-submit"
            disabled={snapshot.busy || !bindRemoteUrl.trim()}
            onClick={() => {
              void model.bindRemote(bindRemoteUrl).then((res) => {
                if (res?.state === 'succeeded') {
                  setBindRemoteUrl('')
                  setShowBindRemote(false)
                }
              })
            }}
          >
            {t('绑定', 'Link')}
          </button>
        </div>
      )}

      {isDeveloper && repo?.initialized && showNewBranch && (
        <div className="gf-git-inline-form" data-testid="git-branch-create-form">
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-branch-create-name"
            aria-label={t('新分支名称', 'New branch name')}
            placeholder={t('输入分支名，例如 feat/part', 'Branch name, e.g. feat/part')}
            value={newBranchName}
            disabled={snapshot.busy}
            onChange={(event) => setNewBranchName(event.target.value)}
          />
          <button
            type="button"
            className="gf-git-mini-btn"
            data-testid="git-branch-create-submit"
            disabled={snapshot.busy || !newBranchName.trim()}
            onClick={() => {
              void model.runBranch({ op: 'create', name: newBranchName.trim(), checkout: true }).then((res) => {
                if (res?.state === 'succeeded') {
                  setNewBranchName('')
                  setShowNewBranch(false)
                }
              })
            }}
          >
            {t('创建', 'Create')}
          </button>
        </div>
      )}

      {isDeveloper && repo?.initialized && showRemoteMgr && (
        <div className="gf-git-remote-drawer" data-testid="git-remote-drawer">
          {remotes.length > 0 && (
            <ul className="gf-git-remote-list">
              {remotes.map((remote) => (
                <li key={remote.name}>
                  <span className="gf-git-remote-name">{remote.name}</span>
                  <span className="gf-git-remote-url" title={remote.url}>{remote.url}</span>
                  <button
                    type="button"
                    className="gf-git-link-button"
                    disabled={snapshot.busy}
                    onClick={() => void model.runRemote({ op: 'remove', name: remote.name })}
                  >
                    {t('移除', 'Remove')}
                  </button>
                </li>
              ))}
            </ul>
          )}
          <div className="gf-git-inline-form">
            <input
              type="text"
              className="gf-git-input gf-git-remote-name-input"
              data-testid="git-remote-name-input"
              aria-label={t('远程名称', 'Remote name')}
              placeholder="origin"
              value={devRemoteName}
              disabled={snapshot.busy}
              onChange={(event) => setDevRemoteName(event.target.value)}
            />
            <input
              type="text"
              className="gf-git-input"
              data-testid="git-remote-url-input"
              aria-label={t('远程地址', 'Remote URL')}
              placeholder={t('输入远程仓库地址', 'Remote URL')}
              value={devRemoteUrl}
              disabled={snapshot.busy}
              onChange={(event) => setDevRemoteUrl(event.target.value)}
            />
            <button
              type="button"
              className="gf-git-mini-btn"
              data-testid="git-remote-save"
              disabled={snapshot.busy || !devRemoteName.trim() || !devRemoteUrl.trim()}
              onClick={() => {
                const name = devRemoteName.trim()
                const exists = remotes.some((r) => r.name === name)
                void model.runRemote({ op: exists ? 'set_url' : 'add', name, url: devRemoteUrl.trim() }).then((res) => {
                  if (res?.state === 'succeeded') setDevRemoteUrl('')
                })
              }}
            >
              {remotes.some((r) => r.name === devRemoteName.trim()) ? t('更新', 'Update') : t('添加', 'Add')}
            </button>
          </div>
        </div>
      )}

      {snapshot.status.phase === 'cancelled' && (
        <CancelledBar message={t('状态读取已取消', 'Repository status read was cancelled')} onRetry={model.runStatus} testid="git-status-cancelled" />
      )}
      {snapshot.status.phase === 'error' && (
        <ErrorBar message={snapshot.status.error || t('读取仓库状态失败', 'Failed to read repository status')} onRetry={model.runStatus} testid="git-status-error" />
      )}
    </header>
  )
}

function ChangesPane({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const repo = snapshot.status.data
  const files = repo?.files ?? []
  return (
    <div className="gf-git-changes">
      {repo?.initialized && (
        <div className="gf-git-section-title">
          <span>{t('工作区更改', 'Working tree changes')} <span className="gf-git-count">{files.length}</span></span>
          <button type="button" className="gf-git-link-button" onClick={model.runStatus} disabled={snapshot.busy}>
            {t('刷新', 'Refresh')}
          </button>
        </div>
      )}
      {repo?.initialized && files.length === 0 && (
        <div className="gf-git-empty" data-testid="git-clean">{t('没有更改', 'No changes')}</div>
      )}
      {files.length > 0 && (
        <ul className="gf-git-file-list" data-testid="git-changes">
          {files.map((file) => (
            <li key={`${file.status}:${file.path}`} className="gf-git-file">
              <span className={`gf-git-file-status status-${statusToken(file.status)}`}>
                {statusGlyph(file.status)}
              </span>
              {model.graphic && (isGraphicPath(file.path) || isGraphicPath(file.old_path ?? ''))
                ? <button type="button" className="gf-git-file-path gf-git-link-button" title={file.path}
                    onClick={() => {
                      model.graphic?.setWorktreeMode('items')
                      model.selectTab('diff')
                      model.graphic?.setFilter(isGraphicPath(file.path) ? file.path : file.old_path ?? '')
                    }}>{file.path}</button>
                : <span className="gf-git-file-path" title={file.path}>{file.path}</span>}
            </li>
          ))}
        </ul>
      )}
      {!repo && snapshot.status.phase === 'loading' && <div className="gf-git-empty">{t('正在读取仓库…', 'Reading repository…')}</div>}
      {!repo && snapshot.status.phase === 'idle' && (
        <div className="gf-git-empty">{snapshot.target ? t('尚未读取仓库', 'Repository not read yet') : t('请选择元件库', 'Select a library')}</div>
      )}
    </div>
  )
}

function FilePatch({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const resource = snapshot.fileDiff
  if (resource.phase === 'error') {
    return (
      <div className="gf-git-file-patch">
        <ErrorBar message={resource.error || t('读取文件差异失败', 'Failed to read file diff')} onRetry={model.retryFile} />
      </div>
    )
  }
  const data = resource.data
  const selection = snapshot.file
  const matches = !!data && !!selection
    && data.target === snapshot.target
    && data.oid === selection.oid
    && data.parentIndex === selection.parentIndex
    && data.path === selection.path
  if (!matches) {
    if (resource.phase === 'cancelled') {
      return (
        <div className="gf-git-file-patch">
          <CancelledBar message={t('已取消读取文件差异', 'File diff read was cancelled')} onRetry={model.retryFile} testid="git-file-cancelled" />
        </div>
      )
    }
    if (resource.phase === 'loading') {
      return <div className="gf-git-file-patch"><div className="gf-git-empty">{t('正在读取文件差异…', 'Reading file diff…')}</div></div>
    }
    return <div className="gf-git-file-patch"><div className="gf-git-empty">{t('尚未读取文件差异', 'File diff not read yet')}</div></div>
  }
  return (
    <div className="gf-git-file-patch" data-testid="git-file-patch">
      {resource.phase === 'cancelled' && (
        <CancelledBar message={t('文件差异刷新已取消，显示上次结果', 'File diff refresh was cancelled; showing the previous result')} onRetry={model.retryFile} testid="git-file-cancelled" />
      )}
      {data.diffBase && <div className="gf-git-muted">{t('比较基准 {oid}', 'Compared with {oid}', { oid: shortOid(data.diffBase) })}</div>}
      {data.oldPath && <div className="gf-git-muted">{t('重命名自 {path}', 'Renamed from {path}', { path: data.oldPath })}</div>}
      {data.binary
        ? <div className="gf-git-empty">{t('二进制文件，无法显示文本差异', 'Binary file; no text diff available')}</div>
        : data.patch.trim()
          ? <pre className="gf-git-patch">{data.patch}</pre>
          : <div className="gf-git-empty">{t('没有文本差异', 'No text diff')}</div>}
      {data.truncated && <div className="gf-git-muted">{t('差异过大，内容已截断', 'Diff is too large and was truncated')}</div>}
    </div>
  )
}

function CommitDetail({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const Modal = React.useContext(GraphicModal)
  const graphic = model.graphic
  const graphicState = React.useSyncExternalStore(graphic?.subscribe ?? noGraphicSubscription,
    graphic?.getSnapshot ?? noGraphicSnapshot)
  const oid = snapshot.selectedOid
  if (!oid) return null
  const detail = snapshot.detail
  if (detail.phase === 'error') {
    return (
      <section className="gf-git-detail" data-testid="git-commit-detail">
        <ErrorBar message={detail.error || t('读取提交详情失败', 'Failed to read commit details')} onRetry={model.retryDetail} />
      </section>
    )
  }
  const data = detail.data
  const matches = !!data
    && data.target === snapshot.target
    && data.oid === oid
    && data.parentIndex === snapshot.parentIndex
  if (!matches) {
    if (detail.phase === 'cancelled') {
      return (
        <section className="gf-git-detail" data-testid="git-commit-detail">
          <CancelledBar message={t('已取消读取提交详情', 'Commit details read was cancelled')} onRetry={model.retryDetail} testid="git-detail-cancelled" />
        </section>
      )
    }
    if (detail.phase === 'loading') {
      return (
        <section className="gf-git-detail" data-testid="git-commit-detail">
          <div className="gf-git-empty">{t('正在读取提交详情…', 'Reading commit details…')}</div>
        </section>
      )
    }
    return (
      <section className="gf-git-detail" data-testid="git-commit-detail">
        <div className="gf-git-empty">{t('尚未读取提交详情', 'Commit details not read yet')}</div>
      </section>
    )
  }
  const commit = data.commit
  const files = data.files ?? []
  const file: GitFileSelection | null = snapshot.file
  const comparison = data.diffBase
    ? t('比较基准 {oid}', 'Compared with {oid}', { oid: shortOid(data.diffBase) })
    : commit.parents.length > 1
      ? t('与父级 {n} 比较', 'Compared with parent {n}', { n: snapshot.parentIndex + 1 })
      : commit.parents.length === 1 ? t('与父提交比较', 'Compared with parent') : t('根提交', 'Root commit')
  return (
    <section className="gf-git-detail" data-testid="git-commit-detail" aria-label={t('提交详情', 'Commit details')}>
      {detail.phase === 'cancelled' && (
        <CancelledBar message={t('提交详情刷新已取消，显示上次结果', 'Commit details refresh was cancelled; showing the previous result')} onRetry={model.retryDetail} testid="git-detail-cancelled" />
      )}
      <div className="gf-git-detail-heading">
        <strong>{t('提交详情', 'Commit details')}</strong>
        <span className="gf-git-oid" data-testid="git-commit-oid" title={commit.oid}>{commit.oid}</span>
      </div>
      <div className="gf-git-detail-subject">{commit.subject}</div>
      <dl className="gf-git-detail-meta">
        <dt>{t('作者', 'Author')}</dt><dd>{commit.author_name}</dd>
        <dt>{t('时间', 'Time')}</dt><dd title={commit.author_time}>{shortDate(commit.author_time)}</dd>
        <dt>{t('父级', 'Parents')}</dt>
        <dd>
          {commit.parents.length === 0 && t('根提交', 'Root commit')}
          {commit.parents.map((parent, index) => (
            <button type="button" key={parent} className="gf-git-parent" title={parent}
              onClick={() => model.selectCommit(parent)}>
              {commit.parents.length > 1 ? `${index + 1}·${shortOid(parent)}` : shortOid(parent)}
            </button>
          ))}
        </dd>
      </dl>
      {commit.body && commit.body.trim() && commit.body.trim() !== commit.subject && (
        <details className="gf-git-detail-body">
          <summary>{t('完整消息', 'Full message')}</summary>
          <pre className="gf-git-message-body">{commit.body}</pre>
        </details>
      )}
      {data.bodyTruncated && <div className="gf-git-muted">{t('提交消息过长，已截断', 'Commit message is too long and was truncated')}</div>}
      {commit.parents.length > 1 && (
        <div className="gf-git-parent-picker">
          <span className="gf-git-muted">{t('比较父级', 'Compare parent')}</span>
          {commit.parents.map((parent, index) => (
            <button type="button" key={parent}
              className={index === snapshot.parentIndex ? 'selected' : ''}
              aria-pressed={index === snapshot.parentIndex}
              title={parent}
              onClick={() => model.setParentIndex(index)}>
              {t('父级', 'Parent')} {index + 1}
            </button>
          ))}
        </div>
      )}
      {graphic && graphicState && <div className="gf-graphic-tools">
        <button type="button" aria-pressed={graphicState.historyMode === 'items'}
          onClick={() => graphic.setHistoryMode('items')}>{t('变更对象', 'Changed objects')}</button>
        <button type="button" aria-pressed={graphicState.historyMode === 'files'}
          onClick={() => graphic.setHistoryMode('files')}>{t('文件', 'Files')}</button>
      </div>}
      {graphic && graphicState?.historyMode === 'items'
        ? <ChangedItemsList model={graphic} Modal={Modal} onSummary={() => graphic.setHistoryMode('files')}
            onText={item => {
              graphic.setHistoryMode('files')
              model.openFile({ oid, path: item.file.path, parentIndex: snapshot.parentIndex })
            }} />
        : <div className="gf-git-detail-files">
        <div className="gf-git-section-title">
          <span>{t('文件', 'Files')} <span className="gf-git-count">{files.length}</span></span>
          <span className="gf-git-muted">{comparison}</span>
        </div>
        {files.length === 0
          ? <div className="gf-git-empty">{t('该提交没有文件变更', 'This commit has no file changes')}</div>
          : (
            <ul className="gf-git-detail-file-list">
              {files.map((entry: GitCommitFile) => {
                const open = file?.oid === commit.oid
                  && file.path === entry.path
                  && file.parentIndex === snapshot.parentIndex
                return (
                  <li key={`${entry.status ?? ''}:${entry.path}`} className={`gf-git-detail-file${open ? ' open' : ''}`}>
                    <button type="button" className="gf-git-detail-file-row" aria-expanded={open}
                      onClick={() => {
                        if (open) model.closeFile()
                        else model.openFile({ oid: commit.oid, path: entry.path, parentIndex: snapshot.parentIndex })
                      }}>
                      <span className={`gf-git-file-status status-${statusToken(entry.status)}`}>
                        {statusGlyph(entry.status)}
                      </span>
                      <span className="gf-git-file-path" title={entry.old_path ? `${entry.old_path} → ${entry.path}` : entry.path}>
                        {entry.path}
                      </span>
                      {(entry.additions != null || entry.deletions != null) && (
                        <span className="gf-git-diffstat">
                          <span className="add">+{entry.additions ?? 0}</span>
                          <span className="del">−{entry.deletions ?? 0}</span>
                        </span>
                      )}
                      {entry.binary && <span className="gf-git-tag">{t('二进制', 'Binary')}</span>}
                    </button>
                    {graphic && (isGraphicPath(entry.path) || isGraphicPath(entry.old_path ?? '')) &&
                      <button type="button" className="gf-git-link-button" onClick={() => {
                        graphic.setHistoryMode('items')
                        graphic.setFilter(isGraphicPath(entry.path) ? entry.path : entry.old_path ?? '')
                      }}>{t('图形', 'Graphics')}</button>}
                    {open && <FilePatch model={model} snapshot={snapshot} />}
                  </li>
                )
              })}
            </ul>
          )}
        {data.filesTruncated && (
          <div className="gf-git-muted">{t('文件列表过长，已截断；请缩小提交或刷新范围', 'File list is too long and was truncated; narrow the commit or refresh')}</div>
        )}
      </div>}
    </section>
  )
}

function HistoryPane({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const history = snapshot.history
  const data = history.data
  const commits = data?.commits ?? []
  const layout = React.useMemo(() => layoutGraph(commits), [commits])
  const rows = layout.rows
  const laneOverflow = layout.laneOverflow
  const refs = React.useMemo(() => groupRefs(data?.refs ?? []), [data?.refs])
  const matches = React.useMemo(() => matchCommits(commits, snapshot.find), [commits, snapshot.find])
  const listRef = React.useRef<HTMLDivElement | null>(null)
  const pendingScroll = React.useRef(snapshot.scrollTop)
  const scrollTimer = React.useRef<number | null>(null)
  const mountedScroll = React.useRef(snapshot.scrollTop)
  const railWidth = layout.railWidth
  const maxGraphShift = Math.max(0, railWidth - GRAPH_RAIL_WIDTH)
  const [graphShift, setGraphShift] = React.useState(0)
  const graphScrollRef = React.useRef<HTMLDivElement | null>(null)

  React.useEffect(() => {
    setGraphShift((shift) => (maxGraphShift <= 0 ? 0 : Math.min(shift, maxGraphShift)))
  }, [maxGraphShift])

  React.useEffect(() => {
    const node = graphScrollRef.current
    if (node && Math.abs(node.scrollLeft - graphShift) > 0.5) node.scrollLeft = graphShift
  }, [graphShift])

  const onGraphScroll = (event: React.UIEvent<HTMLDivElement>) => {
    const next = Math.min(maxGraphShift, Math.max(0, event.currentTarget.scrollLeft))
    setGraphShift((shift) => (shift === next ? shift : next))
  }

  React.useLayoutEffect(() => {
    const node = listRef.current
    if (node) node.scrollTop = mountedScroll.current
  }, [])

  React.useEffect(() => () => {
    if (scrollTimer.current !== null) window.clearTimeout(scrollTimer.current)
    model.setScrollTop(pendingScroll.current)
  }, [model])

  const onScroll = (event: React.UIEvent<HTMLDivElement>) => {
    pendingScroll.current = event.currentTarget.scrollTop
    if (scrollTimer.current !== null) return
    scrollTimer.current = window.setTimeout(() => {
      scrollTimer.current = null
      model.setScrollTop(pendingScroll.current)
    }, 120)
  }

  const selectOffset = (offset: number) => {
    if (!rows.length) return
    const current = Math.max(0, rows.findIndex((row) => row.oid === snapshot.selectedOid))
    const next = Math.min(rows.length - 1, Math.max(0, current + offset))
    const oid = rows[next].oid
    model.selectCommit(oid)
    window.requestAnimationFrame(() => {
      listRef.current
        ?.querySelector(`[data-commit-oid="${oid}"]`)
        ?.scrollIntoView({ block: 'nearest' })
    })
  }

  const onKeyDown = (event: React.KeyboardEvent<HTMLDivElement>) => {
    if (event.key === 'ArrowDown') {
      event.preventDefault()
      selectOffset(1)
    } else if (event.key === 'ArrowUp') {
      event.preventDefault()
      selectOffset(-1)
    } else if (event.key === 'Home') {
      event.preventDefault()
      if (rows[0]) model.selectCommit(rows[0].oid)
    } else if (event.key === 'End') {
      event.preventDefault()
      if (rows[rows.length - 1]) model.selectCommit(rows[rows.length - 1].oid)
    } else if (event.key === 'Enter' && snapshot.selectedOid) {
      event.preventDefault()
      model.selectCommit(snapshot.selectedOid)
    }
  }

  const branches = localBranches(data?.refs ?? [])
  if (snapshot.branchRef && !branches.includes(snapshot.branchRef)) branches.push(snapshot.branchRef)
  const rangeValue = snapshot.range === 'all' ? 'all' : snapshot.branchRef ? `branch:${snapshot.branchRef}` : 'head'
  const caption = snapshot.find.trim() && commits.length > 0 && matches.size === 0
    ? t('没有匹配的已加载提交', 'No matching loaded commits')
    : commits.length
      ? t('{n} 条提交', '{n} commits', { n: commits.length })
        + (matches.size > 0 ? t(' · {n} 条匹配', ' · {n} matched', { n: matches.size }) : '')
      : data?.state === 'unborn' ? t('仓库还没有提交', 'No commits yet') : t('暂无提交', 'No commits to show')
  const stateCaption = history.phase === 'stale'
    ? t('快照已变化，需刷新', 'Snapshot changed; refresh')
    : history.phase === 'cancelled'
      ? data ? t('已取消，显示上次结果', 'Cancelled; showing the previous result') : t('已取消', 'Cancelled')
      : history.phase === 'loading'
        ? t('刷新中…', 'Refreshing…')
        : data?.truncated ? t('结果已截断', 'Results truncated') : data?.page?.has_more ? t('可继续加载', 'More available') : t('已全部加载', 'All loaded')

  return (
    <div className="gf-git-history">
      <div className="gf-git-history-tools">
        <select
          className="kf-select"
          data-testid="git-history-range"
          aria-label={t('历史范围', 'History range')}
          value={rangeValue}
          onChange={(event) => {
            const value = event.target.value
            if (value === 'all') model.setHistoryRange('all')
            else if (value === 'head') model.setHistoryRange('branch')
            else model.setHistoryRange('branch', value.slice('branch:'.length))
          }}
        >
          <option value="all">{t('全部引用', 'All refs')}</option>
          <option value="head">{t('当前分支', 'Current branch')}</option>
          {branches.map((name) => <option key={name} value={`branch:${name}`}>{name}</option>)}
        </select>
        <button type="button" data-testid="git-history-refresh" title={t('刷新只读历史', 'Refresh read-only history')}
          disabled={history.phase === 'loading'} onClick={model.refreshHistory}>
          {t('刷新', 'Refresh')}
        </button>
        {history.phase === 'loading' && (
          <button type="button" data-testid="git-history-cancel" title={t('停止读取历史', 'Stop reading history')}
            onClick={() => { void model.cancelChannel('history') }}>
            {t('停止', 'Stop')}
          </button>
        )}
      </div>
      <input
        className="gf-git-history-find"
        data-testid="git-history-find"
        type="search"
        value={snapshot.find}
        placeholder={t('查找已加载提交：消息 / 作者 / SHA', 'Filter loaded commits: message / author / SHA')}
        aria-label={t('查找已加载提交', 'Filter loaded commits')}
        onChange={(event) => model.setFind(event.target.value)}
      />
      {history.phase === 'cancelled' && (
        <CancelledBar
          message={data ? t('历史刷新已取消，显示上次结果', 'History refresh was cancelled; showing the previous result') : t('已取消读取历史', 'History read was cancelled')}
          onRetry={model.refreshHistory}
          testid="git-history-cancelled"
        />
      )}
      {(history.phase === 'error' || history.phase === 'stale') && (
        <ErrorBar message={history.error || t('读取历史失败', 'Failed to read history')} onRetry={model.refreshHistory} testid="git-history-error" />
      )}
      <div className="gf-git-history-caption">
        <span>{caption}</span>
        <span>{stateCaption}</span>
      </div>
      {(laneOverflow > 0 || data?.truncated || data?.refsTruncated || data?.detached) && (
        <div className="gf-git-history-note">
          {laneOverflow > 0 && (
            <span>{t('轨道超出 74px 视宽，可拖动「轨道」滚动条查看其余 {n} 条并行分支', 'The graph rail exceeds 74px; drag the "Rail" scrollbar to see {n} more parallel branches', { n: laneOverflow })}</span>
          )}
          {data?.detached && <span>{data.headRef ? t('分离 HEAD（{ref}）', 'Detached HEAD ({ref})', { ref: data.headRef }) : t('分离 HEAD', 'Detached HEAD')}</span>}
          {data?.refsTruncated && <span>{t('引用过多，仅显示部分 refs', 'Too many refs; only a subset is shown')}</span>}
          {data?.truncated && <span>{t('结果按预算截断，请缩小范围或刷新', 'Results were truncated by budget; narrow the range or refresh')}</span>}
        </div>
      )}
      {rows.length > 0 && maxGraphShift > 0 && (
        <div className="gf-git-graph-scroll-row">
          <span className="gf-git-graph-scroll-label">{t('轨道', 'Rail')}</span>
          <div
            ref={graphScrollRef}
            className="gf-git-graph-scroll"
            data-testid="git-history-graph-scroll"
            role="scrollbar"
            aria-label={t('历史轨道横向滚动', 'Scroll the history graph rail horizontally')}
            aria-controls="gf-git-history-list"
            aria-orientation="horizontal"
            aria-valuemin={0}
            aria-valuemax={Math.round(maxGraphShift)}
            aria-valuenow={Math.round(graphShift)}
            tabIndex={0}
            title={t('拖动查看完整分支轨道', 'Drag to see the full branch rail')}
            onScroll={onGraphScroll}
          >
            <div className="gf-git-graph-scroll-spacer"
              style={{ width: `calc(100% + ${maxGraphShift}px)` }} />
          </div>
        </div>
      )}
      {history.phase === 'loading' && !data && <div className="gf-git-empty">{t('正在读取历史…', 'Reading history…')}</div>}
      {history.phase === 'empty' && !commits.length && (
        <div className="gf-git-empty">
          {data?.state === 'unborn' ? t('仓库还没有提交；提交后会出现在这里。', 'No commits yet; new commits will appear here.') : t('没有可显示的提交', 'No commits to show')}
        </div>
      )}
      {rows.length > 0 && (
        <div
          className="gf-git-history-list"
          id="gf-git-history-list"
          ref={listRef}
          role="listbox"
          style={graphShift ? { '--gf-git-graph-shift': `${-graphShift}px` } as React.CSSProperties : undefined}
          aria-label={t('提交历史', 'Commit history')}
          tabIndex={0}
          aria-activedescendant={snapshot.selectedOid ? `gf-git-commit-${snapshot.selectedOid}` : undefined}
          onScroll={onScroll}
          onKeyDown={onKeyDown}
        >
          {rows.map((row, index) => {
            const commit = commits[index]
            const selected = snapshot.selectedOid === row.oid
            const dimmed = matches.size > 0 && !matches.has(row.oid)
            return (
              <div
                key={row.oid}
                id={`gf-git-commit-${row.oid}`}
                role="option"
                aria-selected={selected}
                data-commit-oid={row.oid}
                className={`gf-git-history-row${selected ? ' selected' : ''}${dimmed ? ' dimmed' : ''}`}
                title={`${commit.subject}\n${commit.oid}${row.continues ? `\n${t('父级未加载', 'Parent not loaded')}` : ''}`}
                onClick={() => model.selectCommit(row.oid)}
              >
                <GraphCell row={row} laneCount={layout.laneCount} railWidth={railWidth} />
                <span className="gf-git-commit-text">
                  <span className="gf-git-commit-subject">
                    {(refs.get(row.oid) ?? []).slice(0, 4).map((ref) => (
                      <RefBadge key={`${ref.kind}:${ref.name}`} ref={ref} />
                    ))}
                    {(refs.get(row.oid)?.length ?? 0) > 4 && (
                      <span className="gf-git-ref more">+{(refs.get(row.oid)?.length ?? 0) - 4}</span>
                    )}
                    <span className="gf-git-subject">{commit.subject}</span>
                    {row.merge && <span className="gf-git-merge-tag">{t('合并', 'Merge')}</span>}
                  </span>
                  <span className="gf-git-commit-meta">
                    <span className="gf-git-oid" title={commit.oid}>{shortOid(commit.oid)}</span>
                    <span className="gf-git-author">{commit.author_name}</span>
                    <span className="gf-git-date" title={commit.author_time}>{shortDate(commit.author_time)}</span>
                  </span>
                </span>
              </div>
            )
          })}
        </div>
      )}
      {data?.page?.has_more && commits.length < HISTORY_MAX_COMMITS && (
        <button type="button" className="gf-git-load-more" data-testid="git-history-more"
          disabled={history.phase === 'loading' || history.phase === 'stale'} onClick={model.loadMore}>
          {t('加载更多（每次 50 条）', 'Load more (50 at a time)')}
        </button>
      )}
      {commits.length >= HISTORY_MAX_COMMITS && (
        <div className="gf-git-muted gf-git-history-limit">{t('已加载 {n} 条上限，请刷新或缩小范围', 'Loaded the {n}-commit limit; refresh or narrow the range', { n: HISTORY_MAX_COMMITS })}</div>
      )}
      <CommitDetail model={model} snapshot={snapshot} />
    </div>
  )
}

function TextDiffPane({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const diff = snapshot.diff
  return (
    <div className="gf-git-diff-pane">
      <div className="gf-git-history-tools">
        <span className="gf-git-muted">{t('工作区改动', 'Working tree changes')}</span>
        <button type="button" data-testid="git-diff-refresh" disabled={diff.phase === 'loading'}
          onClick={model.refreshDiff}>
          {t('刷新', 'Refresh')}
        </button>
      </div>
      {diff.phase === 'cancelled' && (
        <CancelledBar
          message={diff.data ? t('差异刷新已取消，显示上次结果', 'Diff refresh was cancelled; showing the previous result') : t('已取消读取差异', 'Diff read was cancelled')}
          onRetry={model.refreshDiff}
          testid="git-diff-cancelled"
        />
      )}
      {diff.phase === 'error' && (
        <ErrorBar message={diff.error || t('读取差异失败', 'Failed to read diff')} onRetry={model.refreshDiff} testid="git-diff-error" />
      )}
      {diff.phase === 'loading' && !diff.data && <div className="gf-git-empty">{t('正在读取差异…', 'Reading diff…')}</div>}
      {diff.phase === 'empty' && <div className="gf-git-empty">{t('没有未提交的差异', 'No uncommitted diff')}</div>}
      {diff.data && (
        <pre className="gf-git-diff-output" data-testid="git-diff-output">{diff.data}</pre>
      )}
    </div>
  )
}

function DiffPane({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const Modal = React.useContext(GraphicModal)
  const graphic = model.graphic
  const state = React.useSyncExternalStore(graphic?.subscribe ?? noGraphicSubscription,
    graphic?.getSnapshot ?? noGraphicSnapshot)
  if (!graphic || !state) return <TextDiffPane model={model} snapshot={snapshot} />
  const showText = () => {
    graphic.setWorktreeMode('text')
    model.refreshDiff()
  }
  return <div className="gf-git-diff-pane">
    <div className="gf-graphic-tools">
      <button type="button" aria-pressed={state.worktreeMode === 'items'}
        onClick={() => graphic.setWorktreeMode('items')}>{t('图形变更', 'Graphic changes')}</button>
      <button type="button" aria-pressed={state.worktreeMode === 'text'}
        onClick={showText}>{t('文本差异', 'Text diff')}</button>
    </div>
    {state.worktreeMode === 'items'
      ? <ChangedItemsList model={graphic} Modal={Modal} onSummary={showText} onText={showText} />
      : <TextDiffPane model={model} snapshot={snapshot} />}
  </div>
}

function UninitializedOnboarding({ model, snapshot }: { model: GitModel; snapshot: GitSnapshot }) {
  const t = useT()
  const [initBranch, setInitBranch] = React.useState('main')
  const [initRemote, setInitRemote] = React.useState('')
  const [cloneUrl, setCloneUrl] = React.useState('')
  const [cloneBranch, setCloneBranch] = React.useState('')
  const [cloneDest, setCloneDest] = React.useState('')
  const [pickError, setPickError] = React.useState('')

  const selectedLib = model.selectedLibrary()
  const readOnlyLib = Boolean(selectedLib?.isProtected || selectedLib?.locked)
  const dirEmpty = snapshot.status.data?.directory_empty === true
  const disabled = snapshot.busy || snapshot.running

  const pickAndMaybeClone = async () => {
    setPickError('')
    try {
      const folder = await model.pickCloneFolder()
      if (!folder) return
      setCloneDest(folder)
      if (cloneUrl.trim() && !disabled) {
        await model.runClone({
          url: cloneUrl,
          destination: folder,
          branch: cloneBranch,
          registerAfterClone: true,
        })
      }
    } catch (error) {
      setPickError(error instanceof Error ? error.message : String(error))
    }
  }

  return (
    <div className="gf-git-onboarding" data-testid="git-uninitialized">
      {readOnlyLib && (
        <div className="gf-git-notice warn" data-testid="git-protected-notice" role="note">
          {t(
            '当前库受保护且不可写入，请切换到可写工作库或克隆到新的空目录。',
            'The selected library is read-only. Switch to a writable library or clone into a new empty folder.',
          )}
        </div>
      )}

      <section className="gf-git-onboard-card">
        <h3 className="gf-git-onboard-title">{t('初始化仓库', 'Initialize repository')}</h3>
        <p className="gf-git-onboard-desc">
          {t('为当前元件库创建版本记录并保存初始快照。', 'Start tracking changes for this component library.')}
        </p>
        <div className="gf-git-field-row">
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-init-branch"
            aria-label={t('初始分支名', 'Initial branch')}
            placeholder={t('默认分支，例如 main', 'Default branch, e.g. main')}
            value={initBranch}
            disabled={disabled || readOnlyLib}
            onChange={(event) => setInitBranch(event.target.value)}
          />
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-init-remote"
            aria-label={t('远程仓库地址', 'Remote repository URL')}
            placeholder={t('远程仓库地址，可选', 'Remote repository URL, optional')}
            value={initRemote}
            disabled={disabled || readOnlyLib}
            onChange={(event) => setInitRemote(event.target.value)}
          />
        </div>
        <button
          type="button"
          className="gf-git-primary"
          data-testid="git-init-submit"
          disabled={disabled || readOnlyLib || !snapshot.target}
          onClick={() => void model.runInit({ initialBranch: initBranch.trim() || 'main', remoteUrl: initRemote.trim() })}
        >
          {t('初始化仓库', 'Initialize repository')}
        </button>
      </section>

      <section className="gf-git-onboard-card">
        <h3 className="gf-git-onboard-title">{t('克隆仓库', 'Clone repository')}</h3>
        <p className="gf-git-onboard-desc">
          {dirEmpty && !readOnlyLib
            ? t('当前目录为空，可直接克隆远程仓库。', 'Current folder is empty; you can clone directly into it.')
            : t('当前目录已有内容或受保护，请选择空目录克隆为新的工作库。', 'Choose an empty folder to clone and register a new working library.')}
        </p>
        <div className="gf-git-field-row">
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-clone-url"
            aria-label={t('仓库地址', 'Repository URL')}
            placeholder={t('输入远程仓库地址', 'Enter repository URL')}
            value={cloneUrl}
            disabled={disabled}
            onChange={(event) => setCloneUrl(event.target.value)}
          />
          <input
            type="text"
            className="gf-git-input"
            data-testid="git-clone-branch"
            aria-label={t('分支名', 'Branch name')}
            placeholder={t('分支名，可选', 'Branch name, optional')}
            value={cloneBranch}
            disabled={disabled}
            onChange={(event) => setCloneBranch(event.target.value)}
          />
          {(!dirEmpty || readOnlyLib || cloneDest) && (
            <input
              type="text"
              className="gf-git-input"
              data-testid="git-clone-dest"
              aria-label={t('目标空目录', 'Target empty folder')}
              placeholder={t('选择或输入空目录路径', 'Choose or enter an empty folder')}
              value={cloneDest}
              disabled={disabled}
              onChange={(event) => setCloneDest(event.target.value)}
            />
          )}
        </div>
        {pickError && <div className="gf-git-error" role="alert"><span className="gf-git-error-text">{pickError}</span></div>}
        <div className="gf-git-onboard-actions">
          {dirEmpty && !readOnlyLib && (
            <button
              type="button"
              className="gf-git-primary"
              data-testid="git-clone-current"
              disabled={disabled || !cloneUrl.trim() || !snapshot.target}
              onClick={() => void model.runClone({
                url: cloneUrl,
                destination: snapshot.target,
                branch: cloneBranch,
                registerAfterClone: false,
              })}
            >
              {t('克隆到当前目录', 'Clone into current folder')}
            </button>
          )}
          <button
            type="button"
            className={dirEmpty && !readOnlyLib ? '' : 'gf-git-primary'}
            data-testid="git-clone-pick"
            disabled={disabled}
            onClick={() => void pickAndMaybeClone()}
          >
            {t('选择空目录并新建工作库', 'Choose empty folder & clone')}
          </button>
          {cloneDest.trim() && (
            <button
              type="button"
              data-testid="git-clone-submit"
              disabled={disabled || !cloneUrl.trim()}
              onClick={() => void model.runClone({
                url: cloneUrl,
                destination: cloneDest,
                branch: cloneBranch,
                registerAfterClone: true,
              })}
            >
              {t('开始克隆', 'Clone')}
            </button>
          )}
        </div>
      </section>
    </div>
  )
}

/** The whole Git flow lives in the primary sidebar (WP-001/002/005). */
function GitSidebarPanel({ model }: { model: GitModel }) {
  const t = useT()
  const language = useLanguage()
  const Modal = React.useContext(GraphicModal)
  const snapshot = useGitSnapshot(model)
  const [pullStrategy, setPullStrategy] = React.useState<'merge' | 'rebase'>('merge')
  React.useEffect(() => { void model.start() }, [model])
  const files = snapshot.status.data?.files ?? []
  const isUninitialized = Boolean(snapshot.target) && snapshot.status.data?.initialized === false
  const isDeveloper = snapshot.config.developerMode
  const inConflict = hasActiveConflict(snapshot)
  const artifact = snapshot.task !== null
    || snapshot.status.phase !== 'idle'
    || snapshot.history.phase !== 'idle'
    || snapshot.diff.phase !== 'idle'
    || snapshot.detail.phase !== 'idle'
    || snapshot.fileDiff.phase !== 'idle'
  const outcome = describeTaskOutcome(snapshot.task, language)
  const conflictTask = inConflict && (snapshot.task?.result as Record<string, unknown> | undefined)?.code === 'conflict'
  const defaultModeError = !isDeveloper && !outcome.uncertain && !conflictTask
    ? summarizeDefaultModeError(snapshot.task, language)
    : null
  const hideRedundantDefaultSuccess = !isDeveloper
    && outcome.state === 'succeeded'
    && Boolean(snapshot.pushPipeline.text)
  const showRawOutcome = outcome.uncertain || (
    Boolean(outcome.resultText)
    && !defaultModeError
    && !hideRedundantDefaultSuccess
    && !conflictTask
  )

  const verifyTask = (action: TaskVerificationActionId) => {
    if (action === 'status') {
      model.selectTab('changes')
      model.runStatus()
    } else if (isDeveloper) {
      model.selectTab('history')
      model.refreshHistory()
    } else {
      model.selectTab('diff')
      model.refreshDiff()
    }
  }

  const openDiffGraphic = () => {
    model.selectTab('diff')
    if (model.graphic && model.graphic.getSnapshot().worktreeMode !== 'items') {
      model.graphic.setWorktreeMode('items')
    } else if (!model.graphic) {
      model.refreshDiff()
    }
  }

  return (
    <section
      className="gf-git-panel gf-git-details gf-git-sidebar"
      data-testid="git-panel"
      data-mode={isDeveloper ? 'developer' : 'default'}
      aria-busy={snapshot.running}
    >
      <RepoHeader model={model} snapshot={snapshot} inConflict={inConflict} />
      {snapshot.loadError && (
        <ErrorBar message={snapshot.loadError} onRetry={() => { void model.start() }} testid="git-library-error" />
      )}

      {isUninitialized ? (
        <UninitializedOnboarding model={model} snapshot={snapshot} />
      ) : inConflict ? (
        <ConflictResolver model={model} snapshot={snapshot} Modal={Modal} />
      ) : (
        <>
          <div className="gf-git-tabs" role="tablist" aria-label={t('Git 视图', 'Git view')}>
            <button
              type="button"
              role="tab"
              id="gf-git-tab-changes"
              aria-selected={snapshot.tab === 'changes'}
              aria-controls="gf-git-pane"
              data-testid="git-tab-changes"
              disabled={!snapshot.target}
              className={`gf-git-tab${snapshot.tab === 'changes' ? ' selected' : ''}`}
              onClick={() => model.selectTab('changes')}
            >
              {t('更改', 'Changes')} <span className="gf-git-count">{snapshot.status.data ? files.length : '·'}</span>
            </button>
            {isDeveloper && (
              <button
                type="button"
                role="tab"
                id="gf-git-tab-history"
                aria-selected={snapshot.tab === 'history'}
                aria-controls="gf-git-pane"
                data-testid="git-tab-history"
                disabled={!snapshot.target}
                className={`gf-git-tab${snapshot.tab === 'history' ? ' selected' : ''}`}
                onClick={() => model.selectTab('history')}
              >
                {t('历史', 'History')}
              </button>
            )}
            <button
              type="button"
              role="tab"
              id="gf-git-tab-diff"
              aria-selected={snapshot.tab === 'diff'}
              aria-controls="gf-git-pane"
              data-testid="git-tab-diff"
              disabled={!snapshot.target}
              className={`gf-git-tab${snapshot.tab === 'diff' ? ' selected' : ''}`}
              onClick={() => model.selectTab('diff')}
            >
              {t('差异', 'Diff')}
            </button>
          </div>

          <div
            className="gf-git-tab-pane"
            id="gf-git-pane"
            role="tabpanel"
            aria-labelledby={`gf-git-tab-${snapshot.tab}`}
            data-testid={`git-${snapshot.tab}-pane`}
          >
            {snapshot.tab === 'changes' && <ChangesPane model={model} snapshot={snapshot} />}
            {snapshot.tab === 'history' && isDeveloper && <HistoryPane model={model} snapshot={snapshot} />}
            {snapshot.tab === 'diff' && <DiffPane model={model} snapshot={snapshot} />}
          </div>

          {!isDeveloper ? (
            <>
              <div className="gf-git-commit">
                <textarea
                  data-testid="git-message"
                  rows={2}
                  placeholder={t('变更说明（可选，Ctrl+Enter 推送）', 'Change note (optional, Ctrl+Enter to push)')}
                  aria-label={t('变更说明', 'Change note')}
                  value={snapshot.message}
                  onChange={(event) => model.setMessage(event.target.value)}
                  onKeyDown={(event) => {
                    if ((event.ctrlKey || event.metaKey) && event.key === 'Enter'
                      && !snapshot.busy && !snapshot.running && snapshot.target) {
                      event.preventDefault()
                      void model.runOneClickPush()
                    }
                  }}
                />
                <button
                  type="button"
                  className="gf-git-primary"
                  data-testid="git-push-primary"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => { void model.runOneClickPush() }}
                >
                  {snapshot.pushPipeline.active ? (snapshot.pushPipeline.text || t('正在推送…', 'Pushing…')) : t('推送', 'Push')}
                </button>
              </div>
              {snapshot.pushPipeline.text && !snapshot.pushPipeline.active && !outcome.uncertain && (
                <div
                  className={`gf-git-pipeline-status step-${snapshot.pushPipeline.step}`}
                  data-testid="git-push-pipeline"
                  role="status"
                >
                  {snapshot.pushPipeline.text}
                </div>
              )}
              <div className="gf-git-actions gf-git-default-secondary">
                <button
                  type="button"
                  data-testid="git-fetch"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => { void model.runFetch() }}
                >
                  Fetch
                </button>
                <button
                  type="button"
                  data-testid="git-merge"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => { void model.runMerge({ op: 'start' }) }}
                >
                  Merge
                </button>
                <button
                  type="button"
                  data-testid="git-open-diff"
                  disabled={!snapshot.target}
                  onClick={openDiffGraphic}
                >
                  Diff
                </button>
                {snapshot.canCancel && (
                  <button type="button" className="gf-git-cancel" onClick={() => void model.cancel()}>
                    {t('取消任务', 'Cancel task')}
                  </button>
                )}
              </div>
            </>
          ) : (
            <>
              <div className="gf-git-commit">
                <textarea
                  data-testid="git-message"
                  rows={2}
                  placeholder={t('提交消息（Ctrl+Enter 提交）', 'Message (Ctrl+Enter to commit)')}
                  aria-label={t('提交消息', 'Commit message')}
                  value={snapshot.message}
                  onChange={(event) => model.setMessage(event.target.value)}
                  onKeyDown={(event) => {
                    if ((event.ctrlKey || event.metaKey) && event.key === 'Enter'
                      && snapshot.message.trim() && !snapshot.busy && snapshot.target) {
                      event.preventDefault()
                      void model.runCommit()
                    }
                  }}
                />
                <button
                  type="button"
                  className="gf-git-primary"
                  data-testid="git-commit"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target || !snapshot.message.trim()}
                  onClick={() => void model.runCommit()}
                >
                  {t('提交', 'Commit')}
                </button>
              </div>

              <div className="gf-git-actions gf-git-dev-actions">
                <button
                  type="button"
                  data-testid="git-fetch"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => void model.runFetch()}
                >
                  Fetch
                </button>
                <div className="gf-git-pull-group">
                  <button
                    type="button"
                    data-testid="git-pull"
                    disabled={snapshot.busy || snapshot.running || !snapshot.target}
                    onClick={() => void model.runPull({ strategy: pullStrategy })}
                  >
                    Pull
                  </button>
                  <select
                    className="kf-select gf-git-pull-strategy"
                    data-testid="git-pull-strategy"
                    aria-label={t('拉取策略', 'Pull strategy')}
                    value={pullStrategy}
                    disabled={snapshot.busy || snapshot.running || !snapshot.target}
                    onChange={(event) => setPullStrategy(event.target.value as 'merge' | 'rebase')}
                  >
                    <option value="merge">Merge</option>
                    <option value="rebase">Rebase</option>
                  </select>
                </div>
                <button
                  type="button"
                  data-testid="git-push"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => void model.runPush()}
                >
                  Push
                </button>
                <button
                  type="button"
                  data-testid="git-merge"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => void model.runMerge({ op: 'start' })}
                >
                  Merge
                </button>
                <button
                  type="button"
                  data-testid="git-rebase"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={() => void model.runRebase({ op: 'start' })}
                >
                  Rebase
                </button>
                <button
                  type="button"
                  data-testid="git-status-refresh"
                  disabled={snapshot.busy || snapshot.running || !snapshot.target}
                  onClick={model.runStatus}
                >
                  {t('状态', 'Status')}
                </button>
                {snapshot.config.enablePullRequest && (
                  <button
                    type="button"
                    data-testid="git-pr"
                    className="gf-git-pr-btn"
                    disabled={snapshot.busy || snapshot.running || !snapshot.target}
                    onClick={() => {
                      void model.runPullRequest({
                        op: 'create',
                        title: snapshot.message.trim() || undefined,
                      })
                    }}
                  >
                    Pull Request
                  </button>
                )}
                {snapshot.canCancel && (
                  <button type="button" className="gf-git-cancel" onClick={() => void model.cancel()}>
                    {t('取消任务', 'Cancel task')}
                  </button>
                )}
              </div>
            </>
          )}
        </>
      )}

      {snapshot.running && (
        <div className="gf-git-running" data-testid="git-running" role="status">
          {snapshot.pushPipeline.active && snapshot.pushPipeline.text
            ? snapshot.pushPipeline.text
            : t('任务进行中…', 'Task running…')}
        </div>
      )}
      {artifact && (
        <div
          className="gf-git-task-outcome"
          data-testid="git-task-result"
          data-uncertain={outcome.uncertain ? 'true' : 'false'}
        >
          {outcome.uncertain && (
            <div
              className="gf-git-task-uncertain"
              data-testid="git-task-uncertain"
              data-state={outcome.state || undefined}
              role="note"
            >
              <div className="gf-git-task-uncertain-title">{outcome.title}</div>
              <div className="gf-git-task-uncertain-state" data-testid="git-task-uncertain-state">{outcome.stateLabel}</div>
              <div className="gf-git-task-uncertain-detail">{outcome.detail}</div>
              <div className="gf-git-task-uncertain-actions">
                {outcome.verifyActions.map((action) => (
                  <button
                    key={action.id}
                    type="button"
                    className="gf-git-task-verify"
                    data-testid={`git-task-verify-${action.id}`}
                    disabled={snapshot.busy || snapshot.running || !snapshot.target}
                    onClick={() => verifyTask(action.id)}
                  >
                    {action.label}
                  </button>
                ))}
                <span className="gf-git-task-readonly">{outcome.readOnlyNote}</span>
              </div>
            </div>
          )}
          {defaultModeError && (
            <div className="gf-git-task-friendly-error" data-testid="git-task-friendly-error" role="alert">
              <div className="gf-git-task-friendly-summary">{defaultModeError.summary}</div>
              {defaultModeError.detail && (
                <details className="gf-git-task-friendly-details">
                  <summary>{t('查看详情', 'Details')}</summary>
                  <pre className="gf-git-task-result">{defaultModeError.detail}</pre>
                </details>
              )}
            </div>
          )}
          <div className="gf-git-task-result" data-testid="git-task-result-text" hidden={!showRawOutcome}>
            {showRawOutcome ? outcome.resultText : ''}
          </div>
        </div>
      )}
    </section>
  )
}

export default definePlugin({
  name: 'com.kicad_forge.git_version.frontend',
  apply(ctx) {
    const model = createGitModel({
      createStore: ctx.model.createStore,
      librariesApi: ctx.libraries,
      tasks: ctx.tasks,
      graphics: ctx.graphics,
      configApi: ctx.config,
      commandsApi: ctx.commands,
    })
    ctx.on('dispose', model.dispose)
    ctx.slots.register(sidebarPanel, {
      id: 'git-panel',
      title: 'Git',
      // The manifest declares icon.svg; the host resolves it to an asset URL.
      // Do not inline a second copy of the icon here.
      render: () => <GraphicModal.Provider value={ctx.overlays?.Modal}>
        <GitSidebarPanel model={model} />
      </GraphicModal.Provider>,
    })
  },
})
