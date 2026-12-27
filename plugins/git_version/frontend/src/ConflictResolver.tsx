import * as React from 'react'
import type { PluginModalProps } from '@kiforge/plugin-sdk'
import type { ConflictChoice, ConflictKind, GitConflictItem, GitModel, GitSnapshot } from './model'
import { GraphicDiffView } from './GraphicDiffViewer'
import { useT } from './i18n'

function conflictKindLabel(kind: ConflictKind, t: ReturnType<typeof useT>): string {
  switch (kind) {
    case 'modify_delete':
      return t('修改与删除', 'Modified vs deleted')
    case 'both_added':
      return t('双方新增', 'Added on both sides')
    default:
      return t('双方修改', 'Edited on both sides')
  }
}

function itemKindLabel(kind: GitConflictItem['kind'], t: ReturnType<typeof useT>): string {
  switch (kind) {
    case 'symbol':
      return t('符号', 'Symbol')
    case 'footprint':
      return t('封装', 'Footprint')
    default:
      return t('文件', 'File')
  }
}

function choiceLabel(choice: ConflictChoice | undefined, t: ReturnType<typeof useT>): string {
  if (choice === 'ours') return t('已选我的版本', 'Mine selected')
  if (choice === 'theirs') return t('已选云端版本', 'Cloud selected')
  return t('待选择', 'Pending')
}

export function ConflictResolver({ model, snapshot, Modal }: {
  model: GitModel
  snapshot: GitSnapshot
  Modal?: React.ComponentType<PluginModalProps>
}) {
  const t = useT()
  const [textMode, setTextMode] = React.useState(false)
  const conflicts = snapshot.conflicts
  const data = conflicts.data
  const items = data?.items ?? []
  const selectedItem = items.find((item) => item.id === snapshot.selectedConflictId) ?? items[0] ?? null
  const srcRes = snapshot.conflictSource
  const graphicRes = snapshot.conflictGraphic
  const resolvedCount = items.filter((item) => {
    const c = snapshot.conflictChoices[item.id]
    return c === 'ours' || c === 'theirs'
  }).length
  const allChosen = items.length === 0 || resolvedCount === items.length
  const isDeveloper = snapshot.config.developerMode
  const isRebase = data?.in_rebase === true || snapshot.status.data?.in_rebase === true
  const disabled = snapshot.busy

  React.useEffect(() => {
    setTextMode(false)
  }, [selectedItem?.id])

  const autoMergedTotal = (data?.auto_merged_files ?? []).reduce(
    (sum, entry) => sum + (entry.auto_merged_count || 0),
    0,
  )

  const confirmLabel = (!isDeveloper || snapshot.pushPipeline.waitingForConflict)
    ? t('确认并继续推送', 'Confirm & push')
    : isRebase
      ? t('继续变基', 'Continue Rebase')
      : t('继续合并', 'Continue Merge')

  if (conflicts.phase === 'loading' && !data) {
    return (
      <section className="gf-git-conflict" data-testid="git-conflict-resolver" aria-label={t('冲突处理', 'Conflict resolution')}>
        <div className="gf-git-empty" role="status">{t('正在整理冲突详情…', 'Inspecting conflicts…')}</div>
      </section>
    )
  }

  if (conflicts.phase === 'error' && !data) {
    return (
      <section className="gf-git-conflict" data-testid="git-conflict-resolver" aria-label={t('冲突处理', 'Conflict resolution')}>
        <div className="gf-git-error" role="alert">
          <span className="gf-git-error-text">{conflicts.error || t('无法读取冲突列表', 'Failed to load conflicts')}</span>
          <button type="button" className="gf-git-retry" onClick={model.loadConflictItems}>{t('重试', 'Retry')}</button>
        </div>
      </section>
    )
  }

  const activeChoice = selectedItem ? snapshot.conflictChoices[selectedItem.id] : undefined
  const activeSource = srcRes.data && selectedItem && srcRes.data.item_id === selectedItem.id
    ? srcRes.data
    : null
  const canRenderGraphic = selectedItem && (selectedItem.kind === 'symbol' || selectedItem.kind === 'footprint') && !textMode
  const selectedTitle = selectedItem
    ? (selectedItem.library ? `${selectedItem.library}: ${selectedItem.name}` : selectedItem.name)
    : ''

  return (
    <section className="gf-git-conflict" data-testid="git-conflict-resolver" aria-label={t('冲突处理', 'Conflict resolution')}>
      <div className="gf-git-conflict-header">
        <div className="gf-git-conflict-title-row">
          <strong>{t('解决内容冲突', 'Resolve conflicts')}</strong>
          <span className="gf-git-count" data-testid="git-conflict-progress">
            {resolvedCount}/{items.length}
          </span>
        </div>
        {autoMergedTotal > 0 && (
          <div className="gf-git-muted">
            {t('已自动合并 {n} 项无冲突改动', 'Auto-merged {n} non-conflicting updates', { n: autoMergedTotal })}
          </div>
        )}
        {items.length > 0 && (
          <div className="gf-git-conflict-bulk">
            <button
              type="button"
              data-testid="git-conflict-all-ours"
              disabled={disabled}
              onClick={() => model.chooseAllConflictVersions('ours')}
            >
              {t('全部使用我的版本', 'Use mine for all')}
            </button>
            <button
              type="button"
              data-testid="git-conflict-all-theirs"
              disabled={disabled}
              onClick={() => model.chooseAllConflictVersions('theirs')}
            >
              {t('全部采用云端版本', 'Use cloud for all')}
            </button>
          </div>
        )}
      </div>

      {items.length > 0 && (
        <ul className="gf-git-conflict-list" data-testid="git-conflict-list">
          {items.map((item) => {
            const selected = item.id === selectedItem?.id
            const chosen = snapshot.conflictChoices[item.id]
            const statusClass = chosen ? `chosen-${chosen}` : 'pending'
            return (
              <li key={item.id} className="gf-git-conflict-row">
                <button
                  type="button"
                  data-testid={`git-conflict-item-${item.name}`}
                  aria-pressed={selected}
                  className={selected ? 'selected' : ''}
                  onClick={() => model.selectConflictItem(item.id)}
                >
                  <span className="gf-git-conflict-item-main">
                    <span className="gf-git-tag">{itemKindLabel(item.kind, t)}</span>
                    <span className="gf-git-conflict-item-name" title={item.library ? `${item.library} / ${item.name}` : item.name}>
                      {item.library ? `${item.library}: ${item.name}` : item.name}
                    </span>
                  </span>
                  <span className="gf-git-conflict-item-meta">
                    <span className="gf-git-muted">{conflictKindLabel(item.conflict_kind, t)}</span>
                    <span className={`gf-git-conflict-state ${statusClass}`} data-choice={chosen ?? 'pending'}>
                      {choiceLabel(chosen, t)}
                    </span>
                  </span>
                </button>
              </li>
            )
          })}
        </ul>
      )}

      {selectedItem && (
        <div className="gf-git-conflict-stage">
          {srcRes.phase === 'error' && (
            <div className="gf-git-error" role="alert">
              <span className="gf-git-error-text">{srcRes.error || t('读取冲突内容失败', 'Failed to load conflict')}</span>
              <button type="button" className="gf-git-retry" onClick={model.retryConflictSource}>{t('重试', 'Retry')}</button>
            </div>
          )}
          {srcRes.phase === 'loading' && !activeSource && (
            <div className="gf-git-empty" role="status">{t('正在载入双版本内容…', 'Loading both versions…')}</div>
          )}

          {activeSource && canRenderGraphic && (
            <GraphicDiffView
              title={selectedTitle}
              ariaLabel={selectedTitle}
              data={graphicRes.data}
              loading={graphicRes.phase === 'loading'}
              error={graphicRes.error}
              canvas={snapshot.conflictCanvas}
              setCanvas={model.setConflictCanvas}
              Modal={Modal}
              onRetry={model.retryConflictSource}
              onChangeView={(view) => model.changeConflictGraphicView(view)}
              onText={() => setTextMode(true)}
              testIdPrefix="git-conflict-graphic"
              labels={{
                compare: t('对比', 'Side by side'),
                overlay: t('叠加', 'Overlay'),
                before: t('我的版本', 'Mine'),
                after: t('云端版本', 'Cloud'),
                beforeOpacity: t('我的版本不透明度', 'Mine opacity'),
                afterOpacity: t('云端版本不透明度', 'Cloud opacity'),
                missingBefore: t('我的版本缺少此视图', 'Absent in mine'),
                missingAfter: t('云端版本缺少此视图', 'Absent in cloud'),
                emptyBefore: t('我的版本已删除此项', 'Deleted in mine'),
                emptyAfter: t('云端版本已删除此项', 'Deleted in cloud'),
                textFallback: t('查看文本对比', 'View text diff'),
              }}
            />
          )}

          {activeSource && !canRenderGraphic && (
            <div className="gf-git-conflict-text" data-testid="git-conflict-text-view">
              {(selectedItem.kind === 'symbol' || selectedItem.kind === 'footprint') && (
                <div className="gf-graphic-tools">
                  <button type="button" onClick={() => setTextMode(false)}>{t('返回图形对比', 'Back to graphic view')}</button>
                </div>
              )}
              {activeSource.binary
                ? <div className="gf-git-empty">{t('此文件为二进制内容，无法直接文本对比，请直接选择要保留的版本。', 'Binary content cannot be previewed as text; choose which version to keep.')}</div>
                : activeSource.diff_text?.trim()
                  ? <pre className="gf-git-patch">{activeSource.diff_text}</pre>
                  : (
                    <div className="gf-git-conflict-text-sides">
                      <div className="gf-git-conflict-side">
                        <div className="gf-git-conflict-side-label">{t('我的版本', 'Mine')}</div>
                        <pre className="gf-git-patch">{activeSource.ours_content ?? t('（已删除）', '(Deleted)')}</pre>
                      </div>
                      <div className="gf-git-conflict-side">
                        <div className="gf-git-conflict-side-label">{t('云端版本', 'Cloud')}</div>
                        <pre className="gf-git-patch">{activeSource.theirs_content ?? t('（已删除）', '(Deleted)')}</pre>
                      </div>
                    </div>
                  )}
            </div>
          )}

          <div className="gf-git-conflict-pickers">
            <button
              type="button"
              data-testid="git-conflict-choose-ours"
              aria-pressed={activeChoice === 'ours'}
              className={activeChoice === 'ours' ? 'selected' : ''}
              disabled={disabled}
              onClick={() => model.chooseConflictVersion(selectedItem.id, 'ours')}
            >
              {t('使用我的版本', 'Keep mine')}
            </button>
            <button
              type="button"
              data-testid="git-conflict-choose-theirs"
              aria-pressed={activeChoice === 'theirs'}
              className={activeChoice === 'theirs' ? 'selected' : ''}
              disabled={disabled}
              onClick={() => model.chooseConflictVersion(selectedItem.id, 'theirs')}
            >
              {t('使用云端版本', 'Keep cloud')}
            </button>
          </div>
        </div>
      )}

      {items.length === 0 && (
        <div className="gf-git-empty">
          {t('无冲突条目需要手动选择，可点击下方按钮完成同步。', 'No manual conflict choices needed; confirm below to finish syncing.')}
        </div>
      )}

      <div className="gf-git-conflict-footer">
        <button
          type="button"
          className="gf-git-cancel"
          data-testid="git-conflict-abort"
          disabled={disabled}
          onClick={() => { void model.abortConflictOperation() }}
        >
          {t('放弃', 'Abort')}
        </button>
        <button
          type="button"
          className="gf-git-primary"
          data-testid="git-conflict-confirm"
          disabled={disabled || !allChosen}
          onClick={() => { void model.applyConflictResolutions() }}
        >
          {confirmLabel}
        </button>
      </div>
    </section>
  )
}
