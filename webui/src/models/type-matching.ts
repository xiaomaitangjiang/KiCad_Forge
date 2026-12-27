import { createSnapshotStore } from '@kiforge/plugin-sdk'
import type { MatchingConfig, MatchingEntry, MatchingMessage, MatchingReport, MatchKind, SamplePreview } from '../lib/typeMatching.ts'
import { isObject } from '../lib/typeMatching.ts'
import type { TypeMap } from '../lib/typeMetadata.ts'
import type { RefreshResult } from '../models/workspace.ts'
import type { SymbolScope } from '../hooks/useSymbolScope.ts'
export interface MatchingOptions {
  open: boolean
  typeMap: TypeMap
  onRefreshCommitted(report: MatchingReport | null, previous: RefreshResult | null, restart: boolean): Promise<RefreshResult>
  scope?: SymbolScope
  status?: {version?: {instance_id: string; data_revision: number} | null}
  beginWrite?(): boolean
  endWrite?(): void
}
interface MatchingState {
  saved: MatchingConfig | null
  draft: MatchingConfig | null
  healthy: boolean
  loading: boolean
  busy: string
  barrier: string
  error: MatchingMessage
  notice: MatchingMessage
  preview: MatchingReport | SamplePreview | null
  previewing: boolean
  report: MatchingReport | null
  refresh: RefreshResult | null
  sample: ReturnType<typeof emptySample>
  engine?: unknown
  limits?: Record<string, unknown>
}
import { receiptHostChanged, statusConfirmsReceipt } from '../lib/desktopSession.ts'
import { api } from '../api.ts'
import { configFrom, emptySample, isMatchingReport, isMatchingSamplePreview, parseMatchingRead, sameMatchingContent,
  sampleBody, validateMatchingDraft, matchingError, matchingErrorMessage, matchingMessage as message } from '../lib/typeMatching.ts'

const initial = (): MatchingState => ({ saved: null, draft: null, healthy: false, loading: false, busy: '',
  barrier: '', error: '', notice: '', preview: null, previewing: false, report: null,
  refresh: null, sample: emptySample() })

// 稳定挂载的独立编辑会话。写屏障跨关闭保留，旧读/预览按 token 丢弃。
export function createTypeMatchingModel(options: MatchingOptions, service = api) {
  let current = initial()
  const store = createSnapshotStore(current)
  let mounted = true
  let opened: boolean | undefined
  let readId = 0
  let previewId = 0
  let editId = 0
  let readAbort: AbortController | null = null
  let previewAbort: AbortController | null = null
  let previewMode: string | null = null
  let writeLock = false
  let saveReceipt: {config: MatchingConfig; revision: number} | null = null
  let refreshLock = false
  let reconciledHost: string | null = null

  const update = (patch: Partial<MatchingState>) => {
    if (!mounted) return
    current = { ...current, ...patch }
    store.set(current)
  }

  const invalidatePreview = () => {
    previewId += 1
    previewAbort?.abort()
    update({ preview: null, previewing: false })
  }


  const read = async ({ explicit = false, accepted = null, minRevision }: {explicit?: boolean; accepted?: MatchingConfig | null; minRevision?: number} = {}) => {
    if (writeLock && !accepted) return { status: 'superseded' }
    const id = ++readId
    readAbort?.abort()
    const controller = new AbortController()
    readAbort = controller
    const atStart = current
    const confirmed = accepted || (atStart.barrier === 'save' ? saveReceipt?.config : null)
    const requiredRevision = minRevision ?? (atStart.barrier === 'save' ? saveReceipt?.revision : undefined)
    const dirty = atStart.draft && !sameMatchingContent(atStart.draft, atStart.saved)
    const edits = editId
    update({ loading: true, error: '' })
    const valid = () => mounted && opened && id === readId
    try {
      const raw = await (explicit ? service.reloadTypeMatching(controller.signal) : service.typeMatching(controller.signal))
      if (!valid()) return { status: 'superseded' }
      const result = parseMatchingRead(raw)
      if (result.healthy && requiredRevision !== undefined && result.config && result.config.revision < requiredRevision) {
        throw matchingError('savedVersionUnread')
      }
      const latest = current
      let draft = latest.draft
      const canAdopt = editId === edits && (!dirty || (confirmed && sameMatchingContent(draft, confirmed)))
      if (result.config) {
        draft = canAdopt || !draft ? result.config : { ...draft, revision: result.config.revision }
      }
      // 读取会采用/重订草稿版本；旧配置发出的预览不能留在新草稿下面。
      if (draft !== latest.draft) invalidatePreview()
      // GET 不能证明未知 POST 没有提交；必须由用户显式重新加载恢复。
      const canRecover = latest.barrier === 'save'
        || (explicit && latest.barrier !== 'apply')
      const changedUnderDraft = result.config && latest.saved && latest.draft
        && !sameMatchingContent(latest.draft, latest.saved)
        && latest.saved.revision !== result.config.revision && !confirmed && !explicit
      const barrier = changedUnderDraft ? 'stale' : result.healthy && canRecover ? '' : latest.barrier
      update({ saved: result.config || latest.saved, draft, healthy: result.healthy,
        error: result.errorMessage || result.error, barrier, engine: result.engine, limits: result.limits,
        notice: changedUnderDraft ? message('notices.changedUnderDraft')
          : result.healthy && latest.barrier === 'save' ? message('notices.saved')
          : result.healthy && explicit ? (dirty ? message('notices.reloadedDraft') : message('notices.reloaded')) : latest.notice })
      if (result.healthy && latest.barrier === 'save' && barrier === '') saveReceipt = null
      return { status: result.healthy ? 'published' : 'failed' }
    } catch (cause) {
      if (!valid()) return { status: 'superseded' }
      update({ error: matchingErrorMessage(cause), healthy: false })
      return { status: 'failed', error: cause }
    } finally { if (valid()) update({ loading: false }) }
  }

  const edit = (kind: MatchKind, change: (rows: MatchingEntry[]) => MatchingEntry[]) => {
    if (writeLock || refreshLock || !current.draft) return
    const draft = current.draft
    editId += 1
    invalidatePreview()
    update({ draft: { ...draft, [kind]: change(draft[kind]) }, notice: '',
      barrier: current.barrier === 'applied' ? '' : current.barrier })
  }

  const setSample = (field: string, patch: Partial<{provided: boolean; text: string}>) => {
    const sample = current.sample
    invalidatePreview()
    update({ sample: { ...sample, [field]: { ...sample[field], ...patch } } })
  }

  const discard = () => {
    if (writeLock || refreshLock || !current.saved) return
    editId += 1
    invalidatePreview()
    update({ draft: current.saved, notice: message('notices.discarded') })
  }

  const preview = async (mode: "database" | "sample") => {
    const s = current
    if (writeLock || refreshLock || s.loading || !s.draft || (mode === 'database' && !s.healthy)) return
    const error = validateMatchingDraft(s.draft, options.typeMap, true)
    if (error) { update({ error }); return }
    const id = ++previewId
    previewAbort?.abort()
    const controller = new AbortController()
    previewAbort = controller
    const requestedScope = options.scope
    if (mode === 'database' && !requestedScope) return
    previewMode = mode
    const body = { config: configFrom(s.draft), ...(mode === 'sample'
      ? { sample: sampleBody(s.sample) } : requestedScope?.params) }
    update({ previewing: true, error: '', preview: null })
    const valid = () => mounted && opened && id === previewId
      && (mode === 'sample' || options.scope?.key === requestedScope?.key)
    try {
      const response = await service.previewTypeMatching(body, controller.signal)
      if (!valid()) return
      if (!isObject(response) || !response.ok) throw (isObject(response) && typeof response.error === 'string' && response.error ? new Error(response.error) : matchingError('previewFailed'))
      if (mode === 'sample' && isMatchingSamplePreview(response)) update({ preview: response })
      else if (mode === 'database' && requestedScope && isMatchingReport(response)) {
        update({ preview: { ...response, scopeLabel: requestedScope.label } })
      } else throw matchingError('invalidPreview')
    } catch (cause) { if (valid()) update({ error: matchingErrorMessage(cause) }) }
    finally { if (valid()) update({ previewing: false }) }
  }

  const refreshCommitted = async (restart = false) => {
    if (refreshLock) return
    refreshLock = true
    const { report, refresh } = current
    const previous = refresh?.status === 'failed' ? refresh : null
    update({ busy: 'refresh', barrier: 'apply', refresh: { status: 'pending' } })
    try {
      const result = await options.onRefreshCommitted(report, previous, restart === true)
      if (!mounted) return
      const published = result?.status === 'published'
      update({ refresh: result?.status ? result : { status: 'failed' },
        barrier: published || result?.discarded ? 'applied' : 'apply', notice: result?.discarded
          ? '' : published
          ? message('notices.synchronized')
          : message('notices.refreshRequired') })
    } catch (cause) {
      update({ refresh: { status: 'failed', details: [{ source: 'interface', errorMessage: matchingErrorMessage(cause) }] },
        notice: message('notices.refreshFailed') })
    } finally {
      refreshLock = false
      update({ busy: '' })
    }
  }

  function reconcileStatus(status: MatchingOptions['status']) {
    const { report, refresh, busy } = current
    if (busy || !refresh || refresh.status === 'published' || refresh.discarded) return
    if (status?.version && receiptHostChanged(status, report) && reconciledHost !== status.version.instance_id) {
      reconciledHost = status.version.instance_id
      void refreshCommitted(true)
      return
    }
    if (!statusConfirmsReceipt(status, report)
        || !refresh.details?.some(item => item.source === 'classifying.sources.status'
          && item.status !== 'published')) return
    const details = refresh.details.filter(item => item.source !== 'classifying.sources.status')
    const pending = details.some(item => item.status !== 'published')
    update({ refresh: { status: pending ? 'failed' : 'published', details },
      barrier: pending ? 'apply' : 'applied',
      notice: message(pending ? 'notices.refreshRequired' : 'notices.synchronized') })
  }

  const save = async () => {
    const s = current
    if (writeLock || refreshLock || s.loading || !s.healthy || s.barrier || !s.saved
        || sameMatchingContent(s.draft, s.saved)) return
    const error = validateMatchingDraft(s.draft, options.typeMap, true)
    if (error) { update({ error }); return }
    writeLock = true
    readId += 1
    invalidatePreview()
    const config = configFrom({ ...s.draft, revision: s.saved.revision })
    update({ busy: 'save', error: '', notice: '' })
    try {
      const response = await service.saveTypeMatching({ config, expected_revision: s.saved.revision })
      if (!mounted) return
      if (response?.ok === false) {
        // 服务端明确未提交，仍要求显式 reload 消除 CAS/健康状态不明。
        update({ error: response.error || message('errors.saveRejected'), barrier: 'rejected' })
        return
      }
      if (response?.ok !== true || !Number.isSafeInteger(response.revision) || response.revision <= s.saved.revision) {
        throw matchingError('invalidSave')
      }
      saveReceipt = { config, revision: response.revision }
      update({ barrier: 'save', notice: message('notices.savingRead', { revision: response.revision }) })
      await read({ accepted: config, minRevision: response.revision })
    } catch (cause) {
      if (!mounted) return
      update({ barrier: 'unknown', error: matchingErrorMessage(cause),
        notice: message('notices.saveUnknown') })
    } finally { writeLock = false; update({ busy: '' }) }
  }

  const apply = async () => {
    const s = current
    if (writeLock || refreshLock || s.loading || !s.healthy || s.barrier || !s.saved
        || !sameMatchingContent(s.draft, s.saved) || validateMatchingDraft(s.draft, options.typeMap, true)) return
    const requestedScope = options.scope
    const { beginWrite = () => true, endWrite = () => {} } = options
    if (!requestedScope || !beginWrite()) return
    writeLock = true
    readId += 1
    invalidatePreview()
    reconciledHost = null
    update({ busy: 'apply', error: '', notice: '', report: null, refresh: null })
    try {
      let response
      try { response = await service.applyTypeMatching({ expected_revision: s.saved.revision, ...requestedScope.params }) }
      catch (cause) {
        if (isObject(cause) && isMatchingReport(cause.payload)) response = cause.payload
        else throw cause
      }
      if (!mounted) return
      if (!isMatchingReport(response)) {
        if (isObject(response) && response.ok === false && typeof response.error === 'string') {
          update({ error: response.error, barrier: 'rejected' })
          return
        }
        throw matchingError('invalidApply')
      }
      // 包括部分提交：先落屏障和实际计数，再等待全部读取。
      update({ report: { ...response, scopeLabel: requestedScope.label }, barrier: 'apply', error: response.ok ? '' : response.error || message('errors.partialApply'),
        notice: message('notices.appliedRefreshing', { count: response.summary.type_updated }) })
      await refreshCommitted()
    } catch (cause) {
      update({ barrier: 'unknown', error: matchingErrorMessage(cause),
        notice: message('notices.applyUnknown') })
    } finally { writeLock = false; endWrite(); update({ busy: '' }) }
  }

  // 显式 reload 是恢复动作；保留合法草稿，不借 GET 暗中重试写请求。
  const reload = async () => {
    if (writeLock || refreshLock) return
    invalidatePreview()
    const wasUnknown = current.barrier === 'unknown'
    const result = await read({ explicit: true })
    if (wasUnknown && result.status === 'published') {
      await refreshCommitted()
      // 先保持 applied 屏障，让核对后的用户通过下一次显式 reload 开启新操作。
      if (current.barrier === 'applied') {
        update({ notice: message('notices.recovered') })
      }
    }
  }


  function configure(next: MatchingOptions) {
    mounted = true
    const changedScope = options.scope?.key !== next.scope?.key
    options = next
    if (changedScope && previewMode === 'database') invalidatePreview()
    reconcileStatus(next.status)
    if (opened === next.open) return
    opened = next.open
    if (opened) {
      update({ sample: emptySample(), preview: null, previewing: false })
      return read()
    } else {
      readId += 1; previewId += 1
      readAbort?.abort(); previewAbort?.abort()
      update({ loading: false, previewing: false, sample: emptySample(), preview: null })
    }
  }

  function dispose() {
    mounted = false
    opened = undefined
    readId += 1
    previewId += 1
    readAbort?.abort()
    previewAbort?.abort()
  }

  return { configure, dispose, getSnapshot: store.getSnapshot, subscribe: store.subscribe,
    edit, setSample, discard, preview, save, apply, reload, read, refreshCommitted,
    canClose: () => !writeLock && !refreshLock }
}
