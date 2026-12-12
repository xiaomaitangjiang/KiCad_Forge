import type {
  CommandsContract, ComponentLibrary, ConfigApi, FootprintGraphicDiffResult,
  GraphicsContract, GraphicView, LibrariesContract, ModelApi, SymbolGraphicDiffResult,
  TaskHandle, TaskSnapshot, TasksContract,
} from '@kiforge/plugin-sdk'
import { translate } from './i18n-text.ts'
import { createGraphicModel, initialCanvas } from './graphic-model.ts'
import type { CanvasState } from './graphic-model.ts'

// ---------------------------------------------------------------------------
// Wire payloads (locked with backend-git, task-5)
// ---------------------------------------------------------------------------

export interface GitStatusFile { status: string; path: string; old_path?: string }
export interface GitRemote { name: string; url: string; push_url?: string }
export interface GitBranchEntry { name: string; current: boolean; head_oid?: string; upstream?: string }
export interface GitBranchesData { current: string; branches: GitBranchEntry[] }
export interface GitPrInspectResult {
  ok?: boolean; code?: string; error?: string; provider?: string; remote?: string
  remote_url?: string; base?: string; head?: string; url?: string
  cli_available?: boolean; cli_tool?: string; mode?: string; output?: string
}
export type PrProvider = 'auto' | 'github' | 'gitlab' | 'gitea' | 'custom'
export interface GitPluginConfig {
  developerMode: boolean
  enablePullRequest: boolean
  defaultRemote: string
  prProvider: PrProvider
  customPrUrlTemplate: string
}
export interface GitStatusResult {
  ok?: boolean; initialized?: boolean; root?: string; branch?: string
  last_commit?: string; head_oid?: string | null; changes?: string; files?: GitStatusFile[]
  ahead?: number | string; behind?: number; directory_empty?: boolean
  remotes?: GitRemote[]; upstream?: string; in_merge?: boolean; in_rebase?: boolean
  conflict_files?: string[]; unborn?: boolean; error?: string
}

export type GitTab = 'changes' | 'history' | 'diff'
export type GitRange = 'all' | 'branch'
export type LoadPhase = 'idle' | 'loading' | 'ready' | 'empty' | 'error' | 'stale' | 'cancelled'
export type GitRefKind = 'local' | 'remote' | 'tag'

export interface GitRef {
  name: string
  full_name?: string
  kind: GitRefKind
  target_oid: string
  is_head?: boolean
}

export interface GitCommitSummary {
  oid: string
  parents: string[]
  subject: string
  body?: string
  author_name: string
  author_time: string
  committer_time: string
}

export interface GitHistoryPage {
  snapshot_id: string
  next_cursor: string | null
  has_more: boolean
}

export interface GitHistoryResult {
  ok?: boolean
  code?: string
  error?: string
  schema_version?: string
  repository_identity?: string
  head_oid?: string | null
  head_ref?: string | null
  detached?: boolean
  state?: string
  refs?: GitRef[]
  refs_truncated?: boolean
  commits?: GitCommitSummary[]
  page?: GitHistoryPage
  total?: number | null
  truncated?: boolean
}

export interface GitHistoryData {
  /** Frozen identity of the query that produced this page (range, branch, HEAD). */
  query: string
  repositoryIdentity: string
  headOid: string
  headRef: string
  detached: boolean
  state: string
  refs: GitRef[]
  commits: GitCommitSummary[]
  page: GitHistoryPage | null
  total: number | null
  truncated: boolean
  refsTruncated: boolean
}

export interface GitCommitFile {
  path: string
  status?: string
  old_path?: string | null
  additions?: number | null
  deletions?: number | null
  binary?: boolean
}

export interface GitCommitDetailResult {
  ok?: boolean
  code?: string
  error?: string
  schema_version?: string
  commit?: GitCommitSummary
  files?: GitCommitFile[]
  files_truncated?: boolean
  body_truncated?: boolean
  diff_base?: string | null
}

/** Validated, complete commit detail held by the model. */
export interface GitCommitDetail {
  ok: true
  /** Repository that produced this detail. */
  target: string
  /** Commit and parent identity, frozen when the read starts. */
  oid: string
  parentIndex: number
  schema_version: string
  commit: GitCommitSummary
  files: GitCommitFile[]
  filesTruncated: boolean
  bodyTruncated: boolean
  diffBase: string | null
}

export interface GitCommitFileResult {
  ok?: boolean
  code?: string
  error?: string
  schema_version?: string
  oid?: string
  path?: string
  old_path?: string | null
  status?: string
  diff_base?: string | null
  patch?: string
  truncated?: boolean
  binary?: boolean
}

/** Validated file diff held by the model. */
export interface GitCommitFileView {
  /** Identity of the commit, parent and file this patch belongs to. */
  target: string
  oid: string
  parentIndex: number
  path: string
  oldPath: string | null
  status: string
  diffBase: string | null
  patch: string
  truncated: boolean
  binary: boolean
}

/** One independently addressable read. Loading never blocks the write state. */
export interface GitResource<T> {
  phase: LoadPhase
  data: T | null
  error: string
}

export type ConflictKind = 'both_modified' | 'modify_delete' | 'both_added'
export type ConflictItemKind = 'symbol' | 'footprint' | 'text'
export type ConflictChoice = 'ours' | 'theirs'
export type GraphicRenderData = SymbolGraphicDiffResult | FootprintGraphicDiffResult

export interface GitConflictItem {
  id: string
  kind: ConflictItemKind
  path: string
  name: string
  library: string
  conflict_kind: ConflictKind
  ours_exists: boolean
  theirs_exists: boolean
  chosen: ConflictChoice | null
}

export interface GitConflictItemsData {
  in_merge: boolean
  in_rebase: boolean
  items: GitConflictItem[]
  auto_merged_files: Array<{ path: string; auto_merged_count: number }>
  auto_resolved_ready?: string[]
  has_derived_manifest?: boolean
  warnings: Array<{ path: string; code?: string; error: string }>
}

export interface GitConflictSource {
  item_id: string
  kind: ConflictItemKind
  path: string
  name: string
  conflict_kind: ConflictKind
  ours_content: string | null
  theirs_content: string | null
  diff_text?: string
  binary?: boolean
  truncated?: boolean
}

export type PushStep =
  | 'idle'
  | 'committing'
  | 'fetching'
  | 'syncing'
  | 'conflict'
  | 'pushing'
  | 'refreshing'
  | 'done'
  | 'error'
  | 'uncertain'

export interface PushPipelineState {
  active: boolean
  step: PushStep
  text: string
  waitingForConflict: boolean
  mergedFromRemote: boolean
}

export interface GitFileSelection { oid: string; path: string; parentIndex: number }

export interface GitSnapshot {
  libraries: ComponentLibrary[]
  target: string
  loadError: string
  message: string
  /** Latest write action, kept after it terminates so its output stays visible. */
  task: TaskSnapshot | null
  busy: boolean
  running: boolean
  canCancel: boolean
  tab: GitTab
  config: GitPluginConfig
  status: GitResource<GitStatusResult>
  history: GitResource<GitHistoryData>
  diff: GitResource<string>
  detail: GitResource<GitCommitDetail>
  fileDiff: GitResource<GitCommitFileView>
  branches: GitResource<GitBranchesData>
  conflicts: GitResource<GitConflictItemsData>
  selectedConflictId: string | null
  conflictSource: GitResource<GitConflictSource>
  conflictGraphic: GitResource<GraphicRenderData>
  conflictCanvas: CanvasState
  conflictChoices: Record<string, ConflictChoice>
  pushPipeline: PushPipelineState
  file: GitFileSelection | null
  parentIndex: number
  range: GitRange
  branchRef: string
  find: string
  selectedOid: string | null
  scrollTop: number
}

export const HISTORY_PAGE_SIZE = 50
export const HISTORY_MAX_COMMITS = 500
export const DETAIL_CACHE_LIMIT = 5

// ---------------------------------------------------------------------------
// Payload guards (strict on success shapes, permissive on error envelopes)
// ---------------------------------------------------------------------------

const isRecord = (value: unknown): value is Record<string, unknown> =>
  !!value && typeof value === 'object' && !Array.isArray(value)

function optionalString(data: Record<string, unknown>, key: string): boolean {
  return data[key] === undefined || typeof data[key] === 'string'
}
function optionalBoolean(data: Record<string, unknown>, key: string): boolean {
  return data[key] === undefined || typeof data[key] === 'boolean'
}

function optionalNumber(data: Record<string, unknown>, key: string): boolean {
  return data[key] === undefined || (typeof data[key] === 'number' && Number.isFinite(data[key]))
}

function isRemote(value: unknown): value is GitRemote {
  return isRecord(value)
    && typeof value.name === 'string'
    && typeof value.url === 'string'
    && optionalString(value, 'push_url')
}

export function isStatusResult(value: unknown): value is GitStatusResult {
  if (!isRecord(value)) return false
  for (const key of ['root', 'branch', 'last_commit', 'changes', 'upstream', 'error']) {
    if (!optionalString(value, key)) return false
  }
  if (value.ahead !== undefined && typeof value.ahead !== 'string'
    && !(typeof value.ahead === 'number' && Number.isFinite(value.ahead))) {
    return false
  }
  if (!optionalNumber(value, 'behind')) return false
  for (const key of ['ok', 'initialized', 'directory_empty', 'in_merge', 'in_rebase', 'unborn']) {
    if (!optionalBoolean(value, key)) return false
  }
  if (value.remotes !== undefined && (!Array.isArray(value.remotes) || !value.remotes.every(isRemote))) {
    return false
  }
  if (value.conflict_files !== undefined
    && (!Array.isArray(value.conflict_files) || !value.conflict_files.every((item) => typeof item === 'string'))) {
    return false
  }
  return value.files === undefined || Array.isArray(value.files) && value.files.every((file) =>
    isRecord(file) && typeof file.status === 'string' && typeof file.path === 'string')
}

function isBranchesResult(value: unknown): value is { ok?: boolean; error?: string; current?: string; branches?: GitBranchEntry[] } {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && typeof value.current === 'string'
    && Array.isArray(value.branches)
    && value.branches.every((item) => isRecord(item) && typeof item.name === 'string' && typeof item.current === 'boolean')
}

const VALID_PR_PROVIDERS: readonly PrProvider[] = ['auto', 'github', 'gitlab', 'gitea', 'custom']

export function normalizeGitConfig(raw?: Record<string, unknown> | null): GitPluginConfig {
  const provider = typeof raw?.prProvider === 'string' && VALID_PR_PROVIDERS.includes(raw.prProvider as PrProvider)
    ? raw.prProvider as PrProvider
    : 'auto'
  return {
    developerMode: raw?.developerMode === true,
    enablePullRequest: raw?.enablePullRequest === true,
    defaultRemote: typeof raw?.defaultRemote === 'string' && raw.defaultRemote.trim() ? raw.defaultRemote.trim() : 'origin',
    prProvider: provider,
    customPrUrlTemplate: typeof raw?.customPrUrlTemplate === 'string' ? raw.customPrUrlTemplate : '',
  }
}

function isRef(value: unknown): value is GitRef {
  return isRecord(value)
    && typeof value.name === 'string'
    && (value.full_name === undefined || typeof value.full_name === 'string')
    && (value.kind === 'local' || value.kind === 'remote' || value.kind === 'tag')
    && typeof value.target_oid === 'string'
    && (value.is_head === undefined || typeof value.is_head === 'boolean')
}

function isCommit(value: unknown): value is GitCommitSummary {
  return isRecord(value)
    && typeof value.oid === 'string'
    && Array.isArray(value.parents) && value.parents.every((parent) => typeof parent === 'string')
    && typeof value.subject === 'string'
    && (value.body === undefined || typeof value.body === 'string')
    && typeof value.author_name === 'string'
    && typeof value.author_time === 'string'
    && typeof value.committer_time === 'string'
}

function isPage(value: unknown): value is GitHistoryPage {
  return isRecord(value)
    && typeof value.snapshot_id === 'string'
    && (value.next_cursor === null || typeof value.next_cursor === 'string')
    && typeof value.has_more === 'boolean'
}

function isHistory(value: unknown): value is GitHistoryResult {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && value.schema_version === 'graph_v1'
    && typeof value.repository_identity === 'string'
    && (value.head_oid === undefined || value.head_oid === null || typeof value.head_oid === 'string')
    && (value.head_ref === undefined || value.head_ref === null || typeof value.head_ref === 'string')
    && optionalBoolean(value, 'detached')
    && optionalString(value, 'state')
    && Array.isArray(value.refs) && value.refs.every(isRef)
    && optionalBoolean(value, 'refs_truncated')
    && Array.isArray(value.commits) && value.commits.every(isCommit)
    && isPage(value.page)
    && (value.total === undefined || value.total === null || typeof value.total === 'number')
    && optionalBoolean(value, 'truncated')
}

function isCommitFile(value: unknown): value is GitCommitFile {
  return isRecord(value)
    && typeof value.path === 'string'
    && optionalString(value, 'status')
    && (value.old_path === undefined || value.old_path === null || typeof value.old_path === 'string')
    && (value.additions === undefined || value.additions === null || typeof value.additions === 'number')
    && (value.deletions === undefined || value.deletions === null || typeof value.deletions === 'number')
    && (value.binary === undefined || typeof value.binary === 'boolean')
}

function isDetail(value: unknown): value is GitCommitDetailResult {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && isCommit(value.commit)
    && Array.isArray(value.files) && value.files.every(isCommitFile)
    && optionalBoolean(value, 'files_truncated')
    && optionalBoolean(value, 'body_truncated')
    && (value.diff_base === undefined || value.diff_base === null || typeof value.diff_base === 'string')
}

function isFilePatch(value: unknown): value is GitCommitFileResult {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && typeof value.oid === 'string'
    && typeof value.path === 'string'
    && (value.diff_base === undefined || value.diff_base === null || typeof value.diff_base === 'string')
    && typeof value.patch === 'string'
    && typeof value.truncated === 'boolean'
    && typeof value.binary === 'boolean'
}

interface DiffEnvelope { ok?: boolean; output?: string; error?: string }
function isDiff(value: unknown): value is DiffEnvelope {
  return isRecord(value)
    && optionalBoolean(value, 'ok')
    && optionalString(value, 'output')
    && optionalString(value, 'error')
}

const VALID_CONFLICT_ITEM_KINDS = ['symbol', 'footprint', 'text'] as const
const VALID_CONFLICT_KINDS = ['both_modified', 'modify_delete', 'both_added'] as const

function isConflictItem(value: unknown): value is GitConflictItem {
  return isRecord(value)
    && typeof value.id === 'string'
    && VALID_CONFLICT_ITEM_KINDS.includes(value.kind as ConflictItemKind)
    && typeof value.path === 'string'
    && typeof value.name === 'string'
    && typeof value.library === 'string'
    && VALID_CONFLICT_KINDS.includes(value.conflict_kind as ConflictKind)
    && typeof value.ours_exists === 'boolean'
    && typeof value.theirs_exists === 'boolean'
    && (value.chosen === null || value.chosen === undefined || value.chosen === 'ours' || value.chosen === 'theirs')
}

function isConflictItemsResult(value: unknown): value is ({ ok?: boolean; error?: string } & Partial<GitConflictItemsData>) {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && Array.isArray(value.items)
    && value.items.every(isConflictItem)
}

function isConflictSourceResult(value: unknown): value is ({ ok?: boolean; error?: string } & Partial<GitConflictSource>) {
  if (!isRecord(value)) return false
  if (value.ok === false) return true
  return value.ok === true
    && typeof value.item_id === 'string'
    && typeof value.path === 'string'
    && typeof value.name === 'string'
    && VALID_CONFLICT_ITEM_KINDS.includes(value.kind as ConflictItemKind)
}

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

const terminal = (task: TaskSnapshot) => ['succeeded', 'failed', 'cancelled'].includes(task.state)
const errorText = (error: unknown) => error instanceof Error ? error.message : String(error)
const emptyResource = <T>(): GitResource<T> => ({ phase: 'idle', data: null, error: '' })
const staleOrIdle = <T>(resource: GitResource<T>): GitResource<T> => ({
  ...resource, phase: resource.data ? 'stale' : 'idle', error: '',
})
const idlePushPipeline = (): PushPipelineState => ({
  active: false,
  step: 'idle',
  text: '',
  waitingForConflict: false,
  mergedFromRemote: false,
})

type GitChannel = 'status' | 'history' | 'diff' | 'detail' | 'file' | 'branches' | 'conflicts' | 'conflictSource'
type ResourceKey = 'status' | 'history' | 'diff' | 'detail' | 'fileDiff' | 'branches' | 'conflicts' | 'conflictSource'

const CHANNEL_RESOURCE: Record<GitChannel, ResourceKey> = {
  status: 'status',
  history: 'history',
  diff: 'diff',
  detail: 'detail',
  file: 'fileDiff',
  branches: 'branches',
  conflicts: 'conflicts',
  conflictSource: 'conflictSource',
}

interface ChannelRequest {
  channel: GitChannel
  generation: number
  target: string
  query: string
  /** History reads carry a frozen epoch; status changes can retire them in place. */
  epoch?: number
  handle: TaskHandle<unknown> | null
  off: (() => void) | null
  cancelRequested: boolean
  apply: (result: unknown) => boolean
  onSuccess?: () => void
}

interface ChannelOptions {
  query?: string
  apply: (result: unknown) => boolean
  onSuccess?: () => void
}

/**
 * Observable Git panel model.
 *
 * Writes (commit/init) and reads (status/history/diff/detail/file) have
 * separate lifecycles: a read can never hide or replace the write state, and a
 * write result only invalidates resources instead of replaying reads blind.
 * Every result is bound to the generation, target and query that requested it,
 * so late replies for an abandoned repository or filter are dropped.
 */
export function createGitModel({ createStore, librariesApi, tasks, graphics, configApi, commandsApi }: {
  createStore: ModelApi['createStore']
  librariesApi: LibrariesContract
  tasks: TasksContract
  graphics?: GraphicsContract
  configApi?: ConfigApi
  commandsApi?: CommandsContract
}) {
  const store = createStore<GitSnapshot>({
    libraries: [], target: '', loadError: '', message: '', task: null,
    busy: false, running: false, canCancel: false,
    tab: 'changes',
    config: normalizeGitConfig(configApi?.get()),
    status: emptyResource<GitStatusResult>(),
    history: emptyResource<GitHistoryData>(),
    diff: emptyResource<string>(),
    detail: emptyResource<GitCommitDetail>(),
    fileDiff: emptyResource<GitCommitFileView>(),
    branches: emptyResource<GitBranchesData>(),
    conflicts: emptyResource<GitConflictItemsData>(),
    selectedConflictId: null,
    conflictSource: emptyResource<GitConflictSource>(),
    conflictGraphic: emptyResource<GraphicRenderData>(),
    conflictCanvas: initialCanvas,
    conflictChoices: {},
    pushPipeline: idlePushPipeline(),
    file: null, parentIndex: 0,
    range: 'all', branchRef: '', find: '', selectedOid: null, scrollTop: 0,
  })
  let disposed = false
  let generation = 0
  let starting: Promise<void> | null = null
  let actionBusy = false
  let pushPipelineBusy = false
  let actionHandle: TaskHandle<unknown> | null = null
  let actionOff: (() => void) | null = null
  let submittedMessage: string | null = null
  let historyEpoch = 0
  let conflictRenderSeq = 0
  let conflictRenderAbort: AbortController | null = null
  const channels = new Map<GitChannel, ChannelRequest>()
  const detailCache = new Map<string, GitCommitDetail>()

  const snapshot = () => store.getSnapshot()
  const patch = (values: Partial<GitSnapshot>) => store.update((previous) => ({ ...previous, ...values }))
  const graphic = graphics ? createGraphicModel(createStore, tasks, graphics, snapshot) : null
  const offGraphic = graphic ? store.subscribe(() => graphic.sync()) : undefined
  const offConfig = configApi?.subscribe((next) => {
    if (disposed) return
    const normalized = normalizeGitConfig(next)
    patch({
      config: normalized,
      ...(!normalized.developerMode && snapshot().tab === 'history' ? { tab: 'changes' as const } : {}),
    })
  })

  function stopConflictRender() {
    conflictRenderSeq++
    conflictRenderAbort?.abort()
    conflictRenderAbort = null
  }

  function touch() {
    if (disposed) return
    let canCancel = false
    for (const request of channels.values()) {
      const task = request.handle?.getSnapshot()
      if (task && !terminal(task) && task.cancelable) {
        canCancel = true
        break
      }
    }
    patch({ running: actionBusy || pushPipelineBusy || channels.size > 0, canCancel })
  }

  function historyHeadKey(status: GitStatusResult | null | undefined): string {
    if (!status) return ''
    return `${status.initialized === false ? 'unborn' : 'repo'}|${status.branch ?? ''}|${status.last_commit ?? ''}`
  }

  function historyQuery(range: GitRange, branchRef: string, status: GitStatusResult | null | undefined): string {
    const branch = range === 'branch' ? (branchRef || status?.branch || '') : branchRef
    // Only the implicit "current branch" query follows HEAD. An explicit branch
    // keeps its identity when status reports a different checked-out branch.
    const head = range === 'branch' && !branchRef ? historyHeadKey(status) : ''
    return `${range}|${branch}|${head}`
  }

  function invalidateCurrentBranchHistory() {
    historyEpoch++
    dropChannel('history', true)
    const current = snapshot()
    patch({
      history: current.history.data
        ? { ...current.history, phase: 'stale', error: '' }
        : emptyResource<GitHistoryData>(),
    })
    if (current.tab === 'history') loadHistory()
    touch()
  }

  function queryFor(channel: GitChannel): string {
    const current = snapshot()
    switch (channel) {
      case 'history':
        return historyQuery(current.range, current.branchRef, current.status.data)
      case 'detail':
        return `${current.target}|${current.selectedOid ?? ''}|${current.parentIndex}`
      case 'file':
        return current.file
          ? `${current.target}|${current.file.oid}|${current.file.path}|${current.file.parentIndex}`
          : ''
      case 'conflictSource':
        return `${current.target}|${current.selectedConflictId ?? ''}`
      default:
        return current.target
    }
  }

  function setChannelPhase(channel: GitChannel, phase: LoadPhase, error = '') {
    const key = CHANNEL_RESOURCE[channel]
    const current = snapshot()
    patch({ [key]: { ...current[key], phase, error } } as Partial<GitSnapshot>)
  }

  function markLoading(channel: GitChannel) {
    setChannelPhase(channel, 'loading', '')
  }

  function markCancelled(channel: GitChannel) {
    setChannelPhase(channel, 'cancelled', '')
  }

  function markError(channel: GitChannel, message: string) {
    setChannelPhase(channel, 'error', message)
  }

  async function cancelRequest(request: ChannelRequest) {
    const task = request.handle?.getSnapshot()
    if (!request.handle || !task || terminal(task) || request.cancelRequested) return
    // Read channels are cancellable, but the submit reply has no capability
    // fields until the first poll. Let the host arbitrate an early cancellation.
    request.cancelRequested = true
    try {
      await request.handle.cancel()
    } catch {
      // The terminal subscription still owns cleanup; a failed cancel is a hint, not state.
    }
  }

  function dropChannel(channel: GitChannel, cancel: boolean) {
    const request = channels.get(channel)
    if (!request) return
    channels.delete(channel)
    request.off?.()
    request.off = null
    if (cancel) void cancelRequest(request)
  }

  function finishRequest(request: ChannelRequest, result: unknown) {
    request.off?.()
    request.off = null
    // A late reply for a replaced channel must not delete its successor.
    if (channels.get(request.channel) !== request) return
    channels.delete(request.channel)
    const current = snapshot()
    // History identity is frozen at start; re-deriving it from the live branch
    // would silently drop a completed read and leave loading behind.
    const identityMatches = request.channel === 'history'
      ? request.epoch === historyEpoch
      : request.query === queryFor(request.channel)
    const applies = request.generation === generation
      && request.target === current.target
      && identityMatches
    if (applies && request.apply(result)) request.onSuccess?.()
    touch()
  }

  function failRequest(request: ChannelRequest, message: string) {
    request.off?.()
    request.off = null
    if (channels.get(request.channel) !== request) return
    channels.delete(request.channel)
    const current = snapshot()
    const identityMatches = request.channel === 'history'
      ? request.epoch === historyEpoch
      : request.query === queryFor(request.channel)
    if (request.generation === generation && request.target === current.target && identityMatches) {
      markError(request.channel, message)
    }
    touch()
  }

  function startChannel(channel: GitChannel, action: string, args: Record<string, unknown>, options: ChannelOptions) {
    const current = snapshot()
    if (disposed || !current.target) return
    dropChannel(channel, true)
    const request: ChannelRequest = {
      channel, generation, target: current.target, query: options.query ?? queryFor(channel),
      epoch: channel === 'history' ? historyEpoch : undefined,
      handle: null, off: null, cancelRequested: false,
      apply: options.apply, onSuccess: options.onSuccess,
    }
    channels.set(channel, request)
    markLoading(channel)
    touch()
    void (async () => {
      let handle: TaskHandle<unknown>
      try {
        handle = await tasks.run(action, args) as TaskHandle<unknown>
      } catch (error) {
        if (disposed || channels.get(channel) !== request) return
        failRequest(request, errorText(error))
        return
      }
      if (disposed) return
      if (channels.get(channel) !== request) {
        // Superseded while the host was creating the task (target/filter change):
        // release the backend read instead of leaving it running unobserved.
        try { await handle.cancel() } catch { /* best effort */ }
        return
      }
      request.handle = handle
      touch()
      const publish = () => {
        if (disposed || channels.get(channel) !== request) return
        const task = handle.getSnapshot()
        if (task.state === 'succeeded') finishRequest(request, task.result)
        else if (terminal(task)) {
          failRequest(request, task.error
            ?? (task.state === 'cancelled' ? translate('已取消', 'Cancelled') : translate('任务失败', 'Task failed')))
        } else {
          touch()
        }
      }
      const off = handle.subscribe(publish)
      if (channels.get(channel) !== request) {
        off()
        return
      }
      request.off = off
      publish()
      if (channels.get(channel) !== request) {
        off()
        if (request.off === off) request.off = null
      }
    })()
  }

  // -- reads ---------------------------------------------------------------

  function applyStatus(result: unknown): boolean {
    if (!isStatusResult(result) || result.ok === false) {
      markError('status', isStatusResult(result) && result.error ? result.error : 'Invalid Git status result')
      return false
    }
    const previous = snapshot()
    const previousHead = historyHeadKey(previous.status.data)
    const nextHead = historyHeadKey(result)
    const inConflict = result.in_merge === true
      || result.in_rebase === true
      || (result.conflict_files?.length ?? 0) > 0
    patch({ status: { phase: 'ready', data: result, error: '' } })
    // The implicit "current branch" history is a query over HEAD. When status
    // proves HEAD moved (branch switch, detached, unborn -> first commit), the
    // in-flight read was for a different identity and must be retired.
    if (previous.range === 'branch' && !previous.branchRef && previousHead !== nextHead) {
      invalidateCurrentBranchHistory()
    }
    if (inConflict) {
      const live = snapshot()
      if (!channels.has('conflicts') && (!live.conflicts.data || live.conflicts.phase === 'idle' || live.conflicts.phase === 'stale')) {
        loadConflictItems()
      }
    } else if (previous.conflicts.data || previous.conflicts.phase !== 'idle'
      || previous.selectedConflictId || Object.keys(previous.conflictChoices).length > 0) {
      clearConflictState()
    }
    return true
  }

  function loadStatus(onSuccess?: () => void) {
    const current = snapshot()
    if (!current.target || channels.has('status')) return
    startChannel('status', 'status', { target_library: current.target }, { apply: applyStatus, onSuccess })
  }

  function loadActiveView(force = false) {
    const current = snapshot()
    if (!current.target) return
    if (current.tab === 'history'
      && (force || current.history.phase === 'idle' || current.history.phase === 'stale' || !current.history.data)) {
      loadHistory()
    } else if (current.tab === 'diff' && (!graphic || graphic.getSnapshot().worktreeMode === 'text')
      && (force || current.diff.phase === 'idle' || current.diff.phase === 'stale' || current.diff.data === null)) {
      loadDiff()
    }
  }

  function loadHistory(append = false) {
    const current = snapshot()
    if (!current.target || channels.has('history')) return
    if (append) {
      if (channels.has('history')) return
      if (current.history.phase === 'stale' || current.history.phase === 'error') return
      const data = current.history.data
      if (!data || data.commits.length >= HISTORY_MAX_COMMITS) return
      if (!data.page?.has_more || !data.page.next_cursor) return
    }
    const range = current.range
    const query = historyQuery(range, current.branchRef, current.status.data)
    if (append && current.history.data && current.history.data.query !== query) return
    const args: Record<string, unknown> = {
      target_library: current.target,
      format: 'graph_v1',
      range,
      limit: HISTORY_PAGE_SIZE,
    }
    // Only an explicit branch selection is pinned in the request. The implicit
    // "current branch" read omits branch_ref so it follows HEAD at execution.
    if (range === 'branch' && current.branchRef) args.branch_ref = current.branchRef
    const cursor = append ? current.history.data?.page?.next_cursor : null
    if (cursor) args.cursor = cursor
    // Each dispatch is a new epoch. A reply from an earlier query identity can
    // never apply, even if it arrives after the new channel was installed.
    historyEpoch++
    startChannel('history', 'history', args, {
      query,
      apply: (result) => applyHistory(result, append, query),
    })
  }

  function applyHistory(result: unknown, append: boolean, query: string): boolean {
    if (!isHistory(result)) {
      markError('history', 'Invalid Git history result')
      return false
    }
    if (result.ok === false) {
      const message = result.error || translate('Git 历史读取失败', 'Failed to read Git history')
      if (append && (result.code === 'stale_cursor' || /stale[_-]?cursor/i.test(message))) {
        // The snapshot moved under the cursor. Keep the already loaded page and
        // mark it stale instead of silently mixing two snapshots; refresh is the
        // only way to continue paging.
        const current = snapshot()
        patch({
          history: {
            ...current.history,
            phase: 'stale',
            error: translate('历史快照已变化，请刷新后继续加载', 'The history snapshot changed; refresh before loading more'),
          },
        })
        return false
      }
      markError('history', message)
      return false
    }
    const commits = result.commits ?? []
    const previous = append ? snapshot().history.data : null
    let merged = commits
    if (previous) {
      const seen = new Set(previous.commits.map((commit) => commit.oid))
      merged = [...previous.commits, ...commits.filter((commit) => !seen.has(commit.oid))]
      if (merged.length > HISTORY_MAX_COMMITS) merged = merged.slice(0, HISTORY_MAX_COMMITS)
    }
    patch({
      history: {
        phase: merged.length ? 'ready' : 'empty',
        error: '',
        data: {
          query,
          repositoryIdentity: result.repository_identity ?? '',
          headOid: result.head_oid ?? '',
          headRef: result.head_ref ?? '',
          detached: result.detached === true,
          state: result.state ?? 'ready',
          refs: result.refs ?? [],
          commits: merged,
          page: result.page ?? null,
          total: typeof result.total === 'number' ? result.total : null,
          truncated: result.truncated === true,
          refsTruncated: result.refs_truncated === true,
        },
      },
    })
    return true
  }

  function loadDiff() {
    const current = snapshot()
    if (!current.target || channels.has('diff')) return
    startChannel('diff', 'diff', { target_library: current.target }, {
      query: current.target,
      apply: (result) => {
        if (!isDiff(result)) {
          markError('diff', 'Invalid Git diff result')
          return false
        }
        if (result.ok === false) {
          markError('diff', result.error || translate('Git 差异读取失败', 'Failed to read Git diff'))
          return false
        }
        const output = result.output ?? ''
        patch({ diff: { phase: output.trim() ? 'ready' : 'empty', data: output, error: '' } })
        return true
      },
    })
  }

  function cacheDetail(target: string, key: string, detail: GitCommitDetail) {
    // Keep the map keyed by the full identity; the target segment prevents a
    // detail from another repository ever satisfying this lookup.
    if (!key.startsWith(`${target}|`)) return
    detailCache.delete(key)
    detailCache.set(key, detail)
    while (detailCache.size > DETAIL_CACHE_LIMIT) {
      const oldest = detailCache.keys().next().value
      if (oldest === undefined) break
      detailCache.delete(oldest)
    }
  }

  function loadDetail(oid: string, parentIndex = 0, parentsHint?: string[]) {
    const current = snapshot()
    const target = current.target
    if (!target || !oid) return
    const key = `${target}|${oid}|${parentIndex}`
    const cached = detailCache.get(key)
    dropChannel('detail', true)
    if (cached) {
      const live = snapshot()
      if (live.target === target && live.selectedOid === oid && live.parentIndex === parentIndex) {
        patch({ detail: { phase: 'ready', data: cached, error: '' } })
        touch()
      }
      return
    }
    const known = current.history.data?.commits.find((entry) => entry.oid === oid)
    const detailParents = current.detail.data?.target === target
      && current.detail.data.oid === oid && current.detail.data.parentIndex === parentIndex
      ? current.detail.data.commit.parents
      : []
    const parents = parentsHint ?? known?.parents ?? detailParents
    const parent = parents[parentIndex]
    const args: Record<string, unknown> = { target_library: current.target, oid }
    // Root commits have no parent: the backend must compare against the empty
    // tree, so neither parent nor parent_index may be sent.
    if (parent) {
      args.parent = parent
      args.parent_index = parentIndex
    }
    startChannel('detail', 'commit_detail', args, {
      query: key,
      apply: (result) => {
        if (!isDetail(result)) {
          markError('detail', 'Invalid Git commit detail result')
          return false
        }
        if (result.ok === false) {
          markError('detail', result.error || translate('Git 提交详情读取失败', 'Failed to read Git commit details'))
          return false
        }
        const commit = result.commit
        if (!commit || commit.oid !== oid) {
          markError('detail', translate('Git 提交详情与所选提交不匹配', 'Git commit details do not match the selected commit'))
          return false
        }
        const detail: GitCommitDetail = {
          ok: true,
          target,
          oid,
          parentIndex,
          schema_version: result.schema_version ?? 'commit_detail_v1',
          commit,
          files: result.files ?? [],
          filesTruncated: result.files_truncated === true,
          bodyTruncated: result.body_truncated === true,
          diffBase: result.diff_base ?? null,
        }
        cacheDetail(target, key, detail)
        patch({ detail: { phase: 'ready', data: detail, error: '' } })
        return true
      },
    })
  }

  function loadFile(oid: string, path: string, parentIndex: number) {
    const current = snapshot()
    const target = current.target
    if (!target || !oid || !path) return
    const detail = current.detail.data
    // The parent is only known from a detail that already belongs to this exact
    // target/commit/parent. Without it a request could combine a new parent
    // index with an old file list.
    if (!detail || detail.target !== target || detail.oid !== oid
      || detail.parentIndex !== parentIndex || detail.commit.oid !== oid) return
    const parent = detail.commit.parents[parentIndex]
    const args: Record<string, unknown> = { target_library: target, oid, path }
    if (parent) {
      args.parent = parent
      args.parent_index = parentIndex
    }
    const key = `${target}|${oid}|${path}|${parentIndex}`
    startChannel('file', 'commit_file', args, {
      query: key,
      apply: (result) => {
        if (!isFilePatch(result)) {
          markError('file', 'Invalid Git file diff result')
          return false
        }
        if (result.ok === false) {
          markError('file', result.error || translate('Git 文件差异读取失败', 'Failed to read Git file diff'))
          return false
        }
        if (result.oid !== oid || result.path !== path) {
          markError('file', translate('Git 文件差异与所选文件不匹配', 'Git file diff does not match the selected file'))
          return false
        }
        const patchText = result.patch ?? ''
        const view: GitCommitFileView = {
          target,
          oid,
          parentIndex,
          path,
          oldPath: result.old_path ?? null,
          status: result.status ?? '',
          diffBase: result.diff_base ?? null,
          patch: patchText,
          truncated: result.truncated === true,
          binary: result.binary === true,
        }
        patch({
          fileDiff: {
            phase: view.binary || !view.patch.trim() ? 'empty' : 'ready',
            data: view,
            error: '',
          },
        })
        return true
      },
    })
  }

  function loadBranches() {
    const current = snapshot()
    if (!current.target || channels.has('branches')) return
    startChannel('branches', 'branch', { target_library: current.target, op: 'list' }, {
      query: current.target,
      apply: (result) => {
        if (!isBranchesResult(result)) {
          markError('branches', 'Invalid Git branch list result')
          return false
        }
        if (result.ok === false) {
          markError('branches', result.error || translate('读取分支列表失败', 'Failed to read branches'))
          return false
        }
        patch({
          branches: {
            phase: 'ready',
            error: '',
            data: { current: result.current ?? '', branches: result.branches ?? [] },
          },
        })
        return true
      },
    })
  }

  function clearConflictState(resetPipeline = false) {
    dropChannel('conflicts', true)
    dropChannel('conflictSource', true)
    stopConflictRender()
    patch({
      conflicts: emptyResource<GitConflictItemsData>(),
      selectedConflictId: null,
      conflictSource: emptyResource<GitConflictSource>(),
      conflictGraphic: emptyResource<GraphicRenderData>(),
      conflictCanvas: initialCanvas,
      conflictChoices: {},
      ...(resetPipeline ? { pushPipeline: idlePushPipeline() } : {}),
    })
  }

  function renderConflictGraphic(source: GitConflictSource, view?: Partial<GraphicView>) {
    stopConflictRender()
    if (source.kind !== 'symbol' && source.kind !== 'footprint') {
      patch({ conflictGraphic: emptyResource<GraphicRenderData>() })
      return
    }
    if (!graphics) {
      patch({
        conflictGraphic: {
          phase: 'error',
          data: null,
          error: translate('图形预览服务不可用', 'Graphic preview service unavailable'),
        },
      })
      return
    }
    const seq = conflictRenderSeq
    const controller = new AbortController()
    conflictRenderAbort = controller
    const current = snapshot()
    patch({
      conflictGraphic: {
        phase: 'loading',
        data: current.conflictGraphic.data,
        error: '',
      },
    })
    const fpSrc = (content: string | null) => content === null ? null : { mode: 'content' as const, content }
    const symSrc = (content: string | null) => content === null ? null : {
      mode: 'content' as const,
      content,
      symbolName: source.name,
    }
    const req = source.kind === 'symbol'
      ? graphics.diffSymbol({
          before: symSrc(source.ours_content),
          after: symSrc(source.theirs_content),
          ...view,
        }, controller.signal)
      : graphics.diffFootprint({
          before: fpSrc(source.ours_content),
          after: fpSrc(source.theirs_content),
        }, controller.signal)

    void req.then((data) => {
      if (disposed || seq !== conflictRenderSeq || snapshot().selectedConflictId !== source.item_id) return
      if (conflictRenderAbort === controller) conflictRenderAbort = null
      patch({ conflictGraphic: { phase: 'ready', data, error: '' } })
    }).catch((error) => {
      if (disposed || seq !== conflictRenderSeq || snapshot().selectedConflictId !== source.item_id) return
      if (conflictRenderAbort === controller) conflictRenderAbort = null
      if (controller.signal.aborted) {
        patch({ conflictGraphic: { phase: 'cancelled', data: null, error: '' } })
      } else {
        patch({
          conflictGraphic: {
            phase: 'error',
            data: null,
            error: errorText(error) || translate('图形对比失败', 'Failed to render conflict diff'),
          },
        })
      }
    })
  }

  function loadConflictSource(itemId: string) {
    const current = snapshot()
    const item = current.conflicts.data?.items.find((entry) => entry.id === itemId)
    if (!current.target || !item) return
    stopConflictRender()
    patch({
      conflictSource: emptyResource<GitConflictSource>(),
      conflictGraphic: emptyResource<GraphicRenderData>(),
      conflictCanvas: initialCanvas,
    })
    startChannel('conflictSource', 'conflict_source', {
      target_library: current.target,
      id: item.id,
      kind: item.kind,
      path: item.path,
      name: item.name,
    }, {
      query: `${current.target}|${item.id}`,
      apply: (result) => {
        if (!isConflictSourceResult(result)) {
          markError('conflictSource', 'Invalid Git conflict source result')
          return false
        }
        if (result.ok === false) {
          markError('conflictSource', result.error || translate('读取冲突内容失败', 'Failed to load conflict content'))
          return false
        }
        const source: GitConflictSource = {
          item_id: result.item_id ?? item.id,
          kind: result.kind ?? item.kind,
          path: result.path ?? item.path,
          name: result.name ?? item.name,
          conflict_kind: result.conflict_kind ?? item.conflict_kind,
          ours_content: result.ours_content ?? null,
          theirs_content: result.theirs_content ?? null,
          diff_text: typeof result.diff_text === 'string' ? result.diff_text : undefined,
          binary: result.binary === true,
          truncated: result.truncated === true,
        }
        patch({ conflictSource: { phase: 'ready', data: source, error: '' } })
        renderConflictGraphic(source)
        return true
      },
    })
  }

  function loadConflictItems() {
    const current = snapshot()
    if (!current.target || channels.has('conflicts')) return
    startChannel('conflicts', 'conflict_items', { target_library: current.target }, {
      query: current.target,
      apply: (result) => {
        if (!isConflictItemsResult(result)) {
          markError('conflicts', 'Invalid Git conflict list result')
          return false
        }
        if (result.ok === false) {
          markError('conflicts', result.error || translate('读取冲突列表失败', 'Failed to read conflicts'))
          return false
        }
        const items = result.items ?? []
        const live = snapshot()
        const nextChoices: Record<string, ConflictChoice> = {}
        for (const item of items) {
          const existing = live.conflictChoices[item.id] ?? item.chosen
          if (existing === 'ours' || existing === 'theirs') nextChoices[item.id] = existing
        }
        const selectedStillPresent = live.selectedConflictId && items.some((entry) => entry.id === live.selectedConflictId)
        const nextSelected = selectedStillPresent
          ? live.selectedConflictId
          : (items.find((entry) => !nextChoices[entry.id]) ?? items[0])?.id ?? null
        const selectionChanged = nextSelected !== live.selectedConflictId
        patch({
          conflicts: {
            phase: items.length ? 'ready' : 'empty',
            error: '',
            data: {
              in_merge: result.in_merge === true,
              in_rebase: result.in_rebase === true,
              items,
              auto_merged_files: Array.isArray(result.auto_merged_files) ? result.auto_merged_files : [],
              auto_resolved_ready: Array.isArray(result.auto_resolved_ready) ? result.auto_resolved_ready : [],
              has_derived_manifest: result.has_derived_manifest === true,
              warnings: Array.isArray(result.warnings) ? result.warnings : [],
            },
          },
          conflictChoices: nextChoices,
          selectedConflictId: nextSelected,
        })
        if (nextSelected && (selectionChanged || live.conflictSource.data?.item_id !== nextSelected)) {
          loadConflictSource(nextSelected)
        }
        return true
      },
    })
  }

  // -- writes --------------------------------------------------------------

  const WRITE_ACTIONS_REFRESHING_REPO = new Set([
    'commit', 'init', 'remote', 'branch', 'fetch', 'pull', 'push', 'merge', 'rebase', 'resolve_conflict',
  ])

  function invalidateAfterWrite() {
    historyEpoch++
    for (const channel of [...channels.keys()]) dropChannel(channel, true)
    stopConflictRender()
    detailCache.clear()
    const current = snapshot()
    patch({
      status: staleOrIdle(current.status),
      history: staleOrIdle(current.history),
      diff: staleOrIdle(current.diff),
      branches: staleOrIdle(current.branches),
      conflicts: staleOrIdle(current.conflicts),
      conflictSource: emptyResource<GitConflictSource>(),
      conflictGraphic: emptyResource<GraphicRenderData>(),
      detail: emptyResource<GitCommitDetail>(),
      fileDiff: emptyResource<GitCommitFileView>(),
      file: null,
      selectedOid: null,
      parentIndex: 0,
    })
    graphic?.invalidate()
  }

  async function syncHostAfterRepoUpdate() {
    if (disposed) return
    try { await commandsApi?.importComponentLibrary?.() } catch { /* host import best effort */ }
    try { await commandsApi?.run('refreshAll') } catch { /* host refresh best effort */ }
  }

  async function refreshLibraryCatalog() {
    const items = await librariesApi.componentLibraries()
    if (disposed) return []
    const all = items.filter((item) => !!(item.symbolPath || item.footprintPath))
    const writable = all.filter((item) => item.locked !== true && item.isProtected !== true)
    const libraries = (writable.length ? writable : all).slice(0, 100)
    patch({ libraries, loadError: '' })
    return libraries
  }

  function finishAction(
    task: TaskSnapshot,
    generationAtStart: number,
    targetAtStart: string,
    onCompleted?: (task: TaskSnapshot) => void | Promise<void>,
  ) {
    const message = submittedMessage
    actionOff?.()
    actionOff = null
    actionHandle = null
    actionBusy = false
    submittedMessage = null
    patch({ busy: actionBusy || pushPipelineBusy })
    touch()

    const payload = isRecord(task.result) ? task.result : null
    const isConflictOutcome = payload?.code === 'conflict'
    const shouldRefreshRepo = (task.state === 'succeeded' && WRITE_ACTIONS_REFRESHING_REPO.has(task.action))
      || isConflictOutcome

    if (!shouldRefreshRepo) {
      if (task.state === 'succeeded' && onCompleted) void onCompleted(task)
      if (snapshot().target && snapshot().status.phase === 'idle') loadStatus(() => loadActiveView())
      return
    }
    const current = snapshot()
    if (generationAtStart !== generation || targetAtStart !== current.target) {
      // The write belonged to another repository. Never let it rewrite this one;
      // just make sure the newly selected target gets its own status read.
      if (current.target && current.status.phase === 'idle') loadStatus(() => loadActiveView())
      return
    }
    if (task.action === 'commit' && message !== null && snapshot().message === message) {
      patch({ message: '' })
    }
    invalidateAfterWrite()
    loadStatus(() => loadActiveView(true))
    if (onCompleted) void onCompleted(task)
  }

  type WriteActionName =
    | 'commit' | 'init' | 'clone' | 'remote' | 'branch'
    | 'fetch' | 'pull' | 'push' | 'merge' | 'rebase' | 'pull_request' | 'resolve_conflict'

  function runAction(
    action: WriteActionName,
    extra: Record<string, unknown> = {},
    options: { requireTarget?: boolean; onCompleted?: (task: TaskSnapshot) => void | Promise<void> } = {},
  ): Promise<TaskSnapshot | null> {
    const current = snapshot()
    const requireTarget = options.requireTarget !== false
    if (disposed || actionBusy || (requireTarget && !current.target)) {
      return Promise.resolve(null)
    }
    actionBusy = true
    submittedMessage = action === 'commit' ? current.message : null
    const generationAtStart = generation
    const targetAtStart = current.target
    patch({
      busy: true,
      task: {
        id: '',
        action,
        state: 'queued',
        cancelable: action === 'clone' || action === 'fetch' || action === 'pull' || action === 'push',
      },
    })
    touch()
    const taskArgs = requireTarget
      ? { target_library: targetAtStart, ...extra }
      : { ...extra }

    return new Promise((resolve) => {
      void tasks.run(action, taskArgs).then((handle) => {
        if (disposed || !actionBusy) {
          resolve(null)
          return
        }
        actionHandle = handle
        let settled = false
        const publish = () => {
          if (disposed || actionHandle !== handle) return
          const task = handle.getSnapshot()
          patch({ task })
          if (terminal(task) && !settled) {
            settled = true
            finishAction(task, generationAtStart, targetAtStart, options.onCompleted)
            resolve(task)
          }
        }
        const off = handle.subscribe(publish)
        if (actionHandle !== handle) {
          off()
          if (!settled) {
            settled = true
            resolve(null)
          }
          return
        }
        actionOff = off
        publish()
        if (actionHandle !== handle) {
          off()
          if (actionOff === off) actionOff = null
        }
      }).catch((error) => {
        if (disposed || !actionBusy) {
          resolve(null)
          return
        }
        actionBusy = false
        submittedMessage = null
        const failedTask: TaskSnapshot = {
          id: '', action, state: 'failed', cancelable: false, error: errorText(error),
        }
        patch({ busy: pushPipelineBusy, task: failedTask })
        touch()
        resolve(failedTask)
      })
    })
  }

  function deriveLibraryName(destination: string, url: string): string {
    const destSegment = destination.replace(/[\\/]+$/, '').split(/[\\/]+/).pop() || ''
    if (destSegment) return destSegment
    const urlSegment = url.replace(/[\\/]+$/, '').split('/').pop()?.replace(/\.git$/i, '') || ''
    return urlSegment || translate('克隆工作库', 'Cloned library')
  }

  async function runClone(options: {
    url: string
    destination: string
    branch?: string
    registerAfterClone?: boolean
    libraryName?: string
  }) {
    const destination = options.destination.trim()
    const url = options.url.trim()
    const branch = (options.branch ?? '').trim()
    const currentTarget = snapshot().target
    const registerAfterClone = options.registerAfterClone === true
      || (!currentTarget || destination.toLowerCase() !== currentTarget.toLowerCase())

    const task = await runAction(
      'clone',
      { url, destination, ...(branch ? { branch } : {}) },
      { requireTarget: false },
    )
    if (!task || task.state !== 'succeeded' || disposed) return task

    if (registerAfterClone && librariesApi.registerComponentLibrary) {
      const name = (options.libraryName ?? '').trim() || deriveLibraryName(destination, url)
      const registered = await librariesApi.registerComponentLibrary({
        name,
        symbolPath: destination,
        footprintPath: destination,
        importNow: true,
      })
      if (!disposed) {
        await refreshLibraryCatalog()
        try { await commandsApi?.run('refreshAll') } catch { /* host refresh best effort */ }
        setTarget(componentBase(registered))
      }
      return task
    }

    if (currentTarget && destination.toLowerCase() === currentTarget.toLowerCase()) {
      try { await commandsApi?.importComponentLibrary?.() } catch { /* host import best effort */ }
      try { await commandsApi?.run('refreshAll') } catch { /* host refresh best effort */ }
      if (!disposed) {
        invalidateAfterWrite()
        loadStatus(() => loadActiveView(true))
      }
    }
    return task
  }

  async function runPullRequest(options: {
    op?: 'inspect' | 'create'
    remote?: string
    base?: string
    head?: string
    title?: string
    body?: string
  } = {}) {
    const cfg = snapshot().config
    const task = await runAction('pull_request', {
      op: options.op ?? 'create',
      remote: options.remote ?? cfg.defaultRemote,
      base: options.base ?? '',
      head: options.head ?? '',
      title: options.title ?? '',
      body: options.body ?? '',
      provider: cfg.prProvider,
      custom_url_template: cfg.customPrUrlTemplate,
    })
    const payload = task && isRecord(task.result) ? task.result : null
    if (task?.state === 'succeeded' && payload?.mode === 'browser_url' && typeof payload.url === 'string' && payload.url) {
      try { await commandsApi?.openUrl?.(payload.url) } catch { /* handled by task result fallback */ }
    }
    return task
  }

  function waitForStatus(forceRefresh = false): Promise<GitStatusResult | null> {
    const current = snapshot()
    if (!current.target || disposed) return Promise.resolve(null)
    if (forceRefresh && channels.has('status')) dropChannel('status', true)
    if (!forceRefresh && !channels.has('status') && current.status.phase === 'ready' && current.status.data) {
      return Promise.resolve(current.status.data)
    }
    return new Promise((resolve) => {
      let settled = false
      const settle = () => {
        if (settled) return
        settled = true
        off()
        const live = snapshot()
        resolve(live.status.phase === 'ready' ? live.status.data : null)
      }
      const off = store.subscribe(() => {
        if (disposed || !channels.has('status')) settle()
      })
      if (!channels.has('status')) loadStatus(settle)
      if (!channels.has('status')) settle()
    })
  }

  function taskPayloadCode(task: TaskSnapshot | null): string {
    if (!task || !isRecord(task.result)) return ''
    return typeof task.result.code === 'string' ? task.result.code : ''
  }

  function stopPipelineFromTask(task: TaskSnapshot | null, fallbackText: string, mergedFromRemote = false) {
    if (task?.uncertain) {
      patch({
        pushPipeline: {
          active: false,
          step: 'uncertain',
          text: translate('操作结果待确认，请先检查仓库状态', 'Outcome uncertain; verify repository status'),
          waitingForConflict: false,
          mergedFromRemote,
        },
      })
      return
    }
    patch({
      pushPipeline: {
        active: false,
        step: 'error',
        text: task?.error || fallbackText,
        waitingForConflict: false,
        mergedFromRemote,
      },
    })
  }

  function selectConflictItem(itemId: string) {
    if (disposed) return
    const current = snapshot()
    if (current.selectedConflictId === itemId && current.conflictSource.data?.item_id === itemId) return
    patch({ selectedConflictId: itemId })
    loadConflictSource(itemId)
  }

  function chooseConflictVersion(itemId: string, choice: ConflictChoice) {
    if (disposed) return
    const current = snapshot()
    patch({ conflictChoices: { ...current.conflictChoices, [itemId]: choice } })
  }

  function chooseAllConflictVersions(choice: ConflictChoice) {
    if (disposed) return
    const items = snapshot().conflicts.data?.items ?? []
    const nextChoices: Record<string, ConflictChoice> = {}
    for (const item of items) nextChoices[item.id] = choice
    patch({ conflictChoices: nextChoices })
  }

  function setConflictCanvas(canvas: CanvasState) {
    if (!disposed) patch({ conflictCanvas: canvas })
  }

  function changeConflictGraphicView(view: Partial<GraphicView>) {
    if (disposed) return
    const src = snapshot().conflictSource.data
    if (src) renderConflictGraphic(src, view)
  }

  function retryConflictSource() {
    if (disposed) return
    const current = snapshot()
    if (current.selectedConflictId) loadConflictSource(current.selectedConflictId)
    else loadConflictItems()
  }

  async function abortConflictOperation() {
    const current = snapshot()
    const inRebase = current.conflicts.data?.in_rebase === true || current.status.data?.in_rebase === true
    const task = inRebase
      ? await runAction('rebase', { op: 'abort' })
      : await runAction('merge', { op: 'abort' })
    if (!disposed) {
      if (task?.uncertain) {
        patch({
          pushPipeline: {
            active: false,
            step: 'uncertain',
            text: translate('取消操作结果待确认，请先检查仓库状态', 'Abort outcome uncertain; check repository status'),
            waitingForConflict: false,
            mergedFromRemote: false,
          },
        })
      } else if (task?.state === 'succeeded') {
        clearConflictState(true)
      }
    }
    return task
  }

  async function applyConflictResolutions(options?: { continuePush?: boolean }) {
    const current = snapshot()
    if (disposed || actionBusy || pushPipelineBusy || !current.target) return null
    const items = current.conflicts.data?.items ?? []
    for (const item of items) {
      const c = current.conflictChoices[item.id]
      if (c !== 'ours' && c !== 'theirs') return null
    }
    const resolutions = items.map((item) => ({ id: item.id, choice: current.conflictChoices[item.id] }))
    const wasRebase = current.conflicts.data?.in_rebase === true || current.status.data?.in_rebase === true
    const wasMerge = current.conflicts.data?.in_merge === true || current.status.data?.in_merge === true
    const shouldPush = options?.continuePush ?? (!current.config.developerMode || current.pushPipeline.waitingForConflict)

    pushPipelineBusy = true
    const willResumePush = (shouldPush && !current.config.developerMode) || current.pushPipeline.waitingForConflict
    patch({
      busy: true,
      ...(willResumePush ? {
        pushPipeline: {
          active: true,
          step: 'syncing',
          text: translate('正在完成同步…', 'Finishing sync…'),
          waitingForConflict: true,
          mergedFromRemote: true,
        },
      } : {}),
    })
    touch()
    try {
      const resTask = await runAction('resolve_conflict', { resolutions })
      if (!resTask || resTask.state !== 'succeeded' || disposed) {
        if (resTask?.uncertain) stopPipelineFromTask(resTask, translate('解决冲突结果待确认', 'Conflict resolution outcome uncertain'), true)
        return resTask
      }
      const resolvedPayload = isRecord(resTask.result) ? resTask.result : null
      if (resolvedPayload?.all_resolved === false) return resTask

      let contTask: TaskSnapshot | null = null
      if (wasRebase) {
        contTask = await runAction('rebase', { op: 'continue' })
      } else if (wasMerge) {
        contTask = await runAction('merge', { op: 'continue' })
      }
      if (disposed) return contTask ?? resTask

      if (contTask && taskPayloadCode(contTask) === 'conflict') {
        loadConflictItems()
        return contTask
      }
      if (contTask && contTask.state !== 'succeeded') {
        stopPipelineFromTask(contTask, translate('继续同步失败', 'Failed to continue sync'), true)
        return contTask
      }

      if (willResumePush) {
        return await runOneClickPushInternal({ resumeAfterConflict: true })
      }
      await syncHostAfterRepoUpdate()
      if (disposed) return contTask ?? resTask
      clearConflictState(true)
      return contTask ?? resTask
    } finally {
      pushPipelineBusy = false
      if (!disposed) {
        patch({ busy: actionBusy })
        touch()
      }
    }
  }

  async function runOneClickPush(options: { resumeAfterConflict?: boolean } = {}): Promise<TaskSnapshot | null> {
    const startSnap = snapshot()
    if (disposed || actionBusy || pushPipelineBusy || !startSnap.target) return null
    pushPipelineBusy = true
    patch({ busy: true })
    touch()
    try {
      return await runOneClickPushInternal(options)
    } finally {
      pushPipelineBusy = false
      if (!disposed) {
        patch({ busy: actionBusy })
        touch()
      }
    }
  }

  async function runOneClickPushInternal(options: { resumeAfterConflict?: boolean } = {}): Promise<TaskSnapshot | null> {
    const startSnap = snapshot()
    if (disposed || actionBusy || !startSnap.target) return null
    let mergedFromRemote = options.resumeAfterConflict === true
      ? (startSnap.pushPipeline.mergedFromRemote || true)
      : false

    if (!options.resumeAfterConflict) {
      const status0 = await waitForStatus(true)
      if (disposed) return null
      if (!status0) {
        patch({
          pushPipeline: {
            active: false,
            step: 'error',
            text: translate('无法读取当前工作区状态', 'Failed to read workspace status'),
            waitingForConflict: false,
            mergedFromRemote: false,
          },
        })
        return null
      }
      if (status0.in_merge || status0.in_rebase || (status0.conflict_files?.length ?? 0) > 0) {
        patch({
          pushPipeline: {
            active: false,
            step: 'conflict',
            text: translate('存在尚未解决的冲突，请先完成选择', 'Resolve pending conflicts before pushing'),
            waitingForConflict: true,
            mergedFromRemote: true,
          },
        })
        loadConflictItems()
        return null
      }

      const dirty = (status0.files?.length ?? 0) > 0 || status0.unborn === true
      if (dirty) {
        patch({
          pushPipeline: {
            active: true,
            step: 'committing',
            text: translate('正在保存本地更改…', 'Saving local changes…'),
            waitingForConflict: false,
            mergedFromRemote: false,
          },
        })
        const commitMsg = snapshot().message.trim() || translate('同步元件库变更', 'Sync library changes')
        const commitTask = await runAction('commit', { message: commitMsg })
        if (disposed) return commitTask
        if (!commitTask || commitTask.state !== 'succeeded') {
          stopPipelineFromTask(commitTask, translate('保存本地更改失败', 'Failed to save local changes'), false)
          return commitTask
        }
        patch({ message: '' })
      }

      const status1 = await waitForStatus(false)
      if (disposed) return null
      if (!status1?.remotes?.length) {
        patch({
          pushPipeline: {
            active: false,
            step: 'done',
            text: translate('已保存到本地，绑定远程仓库后可推送', 'Saved locally; bind a remote repository to push'),
            waitingForConflict: false,
            mergedFromRemote: false,
          },
        })
        return snapshot().task
      }

      patch({
        pushPipeline: {
          active: true,
          step: 'fetching',
          text: translate('正在检查更新…', 'Checking updates…'),
          waitingForConflict: false,
          mergedFromRemote: false,
        },
      })
      const fetchTask = await runAction('fetch', { remote: '' })
      if (disposed) return fetchTask
      if (!fetchTask || fetchTask.state !== 'succeeded') {
        stopPipelineFromTask(fetchTask, translate('检查更新失败', 'Failed to check for updates'), false)
        return fetchTask
      }

      const status2 = await waitForStatus(false)
      if (disposed) return fetchTask
      const fetchPayload = isRecord(fetchTask.result) ? fetchTask.result : null
      const behindCount = Number(status2?.behind ?? fetchPayload?.behind ?? 0)
      if (behindCount > 0) {
        mergedFromRemote = true
        patch({
          pushPipeline: {
            active: true,
            step: 'syncing',
            text: translate('正在同步…', 'Syncing…'),
            waitingForConflict: false,
            mergedFromRemote: true,
          },
        })
        const mergeTask = await runAction('merge', { op: 'start' })
        if (disposed) return mergeTask
        if (taskPayloadCode(mergeTask) === 'conflict') {
          patch({
            pushPipeline: {
              active: false,
              step: 'conflict',
              text: translate('存在冲突，请选择保留的版本', 'Conflicts detected; choose which versions to keep'),
              waitingForConflict: true,
              mergedFromRemote: true,
            },
          })
          loadConflictItems()
          return mergeTask
        }
        if (!mergeTask || mergeTask.state !== 'succeeded') {
          stopPipelineFromTask(mergeTask, translate('同步失败', 'Sync failed'), true)
          return mergeTask
        }
      }
    }

    patch({
      pushPipeline: {
        active: true,
        step: 'pushing',
        text: translate('正在推送…', 'Pushing…'),
        waitingForConflict: false,
        mergedFromRemote,
      },
    })
    let pushTask = await runAction('push', {})
    if (disposed) return pushTask

    if (taskPayloadCode(pushTask) === 'rejected_non_ff') {
      mergedFromRemote = true
      patch({
        pushPipeline: {
          active: true,
          step: 'syncing',
          text: translate('正在同步…', 'Syncing…'),
          waitingForConflict: false,
          mergedFromRemote: true,
        },
      })
      const retryFetch = await runAction('fetch', { remote: '' })
      if (disposed) return retryFetch
      if (!retryFetch || retryFetch.state !== 'succeeded') {
        stopPipelineFromTask(retryFetch, translate('同步前检查更新失败', 'Failed to check updates'), true)
        return retryFetch
      }
      const retryMerge = await runAction('merge', { op: 'start' })
      if (disposed) return retryMerge
      if (taskPayloadCode(retryMerge) === 'conflict') {
        patch({
          pushPipeline: {
            active: false,
            step: 'conflict',
            text: translate('存在冲突，请选择保留的版本', 'Conflicts detected; choose which versions to keep'),
            waitingForConflict: true,
            mergedFromRemote: true,
          },
        })
        loadConflictItems()
        return retryMerge
      }
      if (!retryMerge || retryMerge.state !== 'succeeded') {
        stopPipelineFromTask(retryMerge, translate('同步失败', 'Sync failed'), true)
        return retryMerge
      }
      patch({
        pushPipeline: {
          active: true,
          step: 'pushing',
          text: translate('正在推送…', 'Pushing…'),
          waitingForConflict: false,
          mergedFromRemote: true,
        },
      })
      pushTask = await runAction('push', {})
      if (disposed) return pushTask
    }

    if (!pushTask || pushTask.state !== 'succeeded') {
      stopPipelineFromTask(pushTask, translate('推送失败', 'Push failed'), mergedFromRemote)
      return pushTask
    }

    if (mergedFromRemote) {
      patch({
        pushPipeline: {
          active: true,
          step: 'refreshing',
          text: translate('正在刷新元件库…', 'Refreshing library…'),
          waitingForConflict: false,
          mergedFromRemote: true,
        },
      })
      await syncHostAfterRepoUpdate()
      if (disposed) return pushTask
    }

    patch({
      pushPipeline: {
        active: false,
        step: 'done',
        text: translate('推送完成', 'Pushed'),
        waitingForConflict: false,
        mergedFromRemote,
      },
    })
    return pushTask
  }

  async function bindRemote(url: string, name?: string) {
    const cleanUrl = url.trim()
    if (!cleanUrl) return null
    const current = snapshot()
    const remoteName = (name ?? '').trim() || current.config.defaultRemote || 'origin'
    const exists = current.status.data?.remotes?.some((item) => item.name === remoteName) === true
    return await runAction('remote', {
      op: exists ? 'set_url' : 'add',
      name: remoteName,
      url: cleanUrl,
    })
  }

  // -- public surface ------------------------------------------------------

  function setTarget(target: string) {
    if (disposed || target === snapshot().target) return
    generation++
    historyEpoch++
    for (const channel of [...channels.keys()]) dropChannel(channel, true)
    stopConflictRender()
    detailCache.clear()
    graphic?.resetRepository()
    patch({
      target,
      task: null,
      busy: actionBusy,
      status: emptyResource<GitStatusResult>(),
      history: emptyResource<GitHistoryData>(),
      diff: emptyResource<string>(),
      detail: emptyResource<GitCommitDetail>(),
      fileDiff: emptyResource<GitCommitFileView>(),
      branches: emptyResource<GitBranchesData>(),
      conflicts: emptyResource<GitConflictItemsData>(),
      selectedConflictId: null,
      conflictSource: emptyResource<GitConflictSource>(),
      conflictGraphic: emptyResource<GraphicRenderData>(),
      conflictCanvas: initialCanvas,
      conflictChoices: {},
      pushPipeline: idlePushPipeline(),
      file: null,
      selectedOid: null, range: 'all', branchRef: '', find: '', scrollTop: 0, parentIndex: 0,
    })
    if (target) loadStatus(() => loadActiveView())
    else touch()
  }

  function start() {
    if (disposed) return Promise.resolve()
    if (!starting) {
      starting = Promise.resolve().then(() => refreshLibraryCatalog()).then((libraries) => {
        if (disposed) return
        if (!snapshot().target && libraries[0]) setTarget(componentBase(libraries[0]))
      }).catch((error) => {
        starting = null
        if (!disposed) patch({ loadError: errorText(error) })
      })
    }
    return starting
  }

  function selectTab(tab: GitTab) {
    if (disposed) return
    patch({ tab })
    if (!snapshot().target) return
    if (tab === 'history') loadHistory()
    else if (tab === 'diff' && (!graphic || graphic.getSnapshot().worktreeMode === 'text')) loadDiff()
    else if (snapshot().status.phase === 'idle' || snapshot().status.phase === 'stale') loadStatus()
  }

  function setHistoryRange(range: GitRange, branchRef = '') {
    if (disposed) return
    const current = snapshot()
    if (range === current.range && branchRef === current.branchRef) return
    historyEpoch++
    dropChannel('history', true)
    patch({
      range,
      branchRef: range === 'branch' ? branchRef : '',
      history: emptyResource<GitHistoryData>(),
      detail: emptyResource<GitCommitDetail>(),
      file: null,
      fileDiff: emptyResource<GitCommitFileView>(),
      selectedOid: null,
      scrollTop: 0,
    })
    dropChannel('detail', true)
    dropChannel('file', true)
    if (current.tab === 'history') loadHistory()
  }

  function setFind(find: string) {
    if (!disposed) patch({ find })
  }

  function setScrollTop(scrollTop: number) {
    if (disposed) return
    const value = Math.max(0, Math.round(scrollTop))
    if (value !== snapshot().scrollTop) patch({ scrollTop: value })
  }

  function selectCommit(oid: string) {
    if (disposed) return
    const current = snapshot()
    const detail = current.detail.data
    const sameIdentity = !!detail
      && detail.target === current.target
      && detail.oid === oid
      && detail.parentIndex === 0
      && current.selectedOid === oid
      && current.parentIndex === 0
    if (sameIdentity) return
    // The previous detail and any expanded file belong to another identity.
    // Clear them before loading, so no old file button can survive under the
    // new selected OID.
    dropChannel('detail', true)
    dropChannel('file', true)
    patch({
      selectedOid: oid,
      parentIndex: 0,
      detail: emptyResource<GitCommitDetail>(),
      file: null,
      fileDiff: emptyResource<GitCommitFileView>(),
    })
    if (oid) loadDetail(oid, 0)
  }

  function openFile(selection: GitFileSelection | string, parentIndex?: number) {
    if (disposed) return
    const current = snapshot()
    const target = current.target
    const oid = typeof selection === 'string' ? current.selectedOid ?? '' : selection.oid
    const path = typeof selection === 'string' ? selection : selection.path
    const index = typeof selection === 'string'
      ? (typeof parentIndex === 'number' ? Math.max(0, Math.round(parentIndex)) : current.parentIndex)
      : Math.max(0, Math.round(selection.parentIndex))
    if (!target || !oid || !path || current.selectedOid !== oid) return
    const detail = current.detail.data
    // Explicitly require the rendered detail and the clicked row to describe
    // the current target/commit/parent. This rejects late or stale buttons.
    if (!detail || detail.target !== target || detail.oid !== oid
      || detail.parentIndex !== index || detail.commit.oid !== oid) return
    if (!detail.files.some((file) => file.path === path || file.old_path === path)) return
    if (current.file?.oid === oid && current.file.path === path && current.file.parentIndex === index
      && current.fileDiff.data && current.fileDiff.phase !== 'error') return
    patch({
      file: { oid, path, parentIndex: index },
      fileDiff: { phase: 'idle', data: null, error: '' },
    })
    loadFile(oid, path, index)
  }

  function closeFile() {
    if (disposed) return
    dropChannel('file', true)
    patch({ file: null, fileDiff: emptyResource<GitCommitFileView>() })
    touch()
  }

  function setParentIndex(parentIndex: number) {
    if (disposed) return
    const current = snapshot()
    const index = Math.max(0, Math.round(parentIndex))
    if (index === current.parentIndex) return
    const parents = current.detail.data?.target === current.target
      && current.detail.data.oid === current.selectedOid
      ? current.detail.data.commit.parents
      : undefined
    dropChannel('detail', true)
    dropChannel('file', true)
    // A file expanded under the previous parent cannot be re-used under the
    // new one. Close it and let the user pick from the new parent's file list.
    patch({
      parentIndex: index,
      detail: emptyResource<GitCommitDetail>(),
      file: null,
      fileDiff: emptyResource<GitCommitFileView>(),
    })
    if (current.selectedOid) loadDetail(current.selectedOid, index, parents)
  }

  function refresh() {
    if (disposed || !snapshot().target) return
    loadStatus(() => loadActiveView(true))
  }

  function refreshHistory() {
    if (disposed || !snapshot().target) return
    loadHistory()
  }

  function refreshDiff() {
    if (disposed || !snapshot().target) return
    loadDiff()
  }

  function loadMore() {
    if (disposed) return
    loadHistory(true)
  }

  function retryDetail() {
    const current = snapshot()
    if (current.selectedOid) loadDetail(current.selectedOid, current.parentIndex)
  }

  function retryFile() {
    const file = snapshot().file
    if (file) loadFile(file.oid, file.path, file.parentIndex)
  }

  function detachChannel(channel: GitChannel): ChannelRequest | null {
    const request = channels.get(channel)
    // Only the request that still owns the channel may settle it. New reads
    // started while cancellations are in flight keep their own loading state.
    if (!request) return null
    channels.delete(channel)
    request.off?.()
    request.off = null
    markCancelled(channel)
    return request
  }

  async function cancelChannel(channel: GitChannel) {
    if (disposed) return
    const request = detachChannel(channel)
    if (!request) return
    // A cancel receipt is not the terminal state. The resource is already
    // detached from the old channel, so the backend may finish on its own
    // without publishing or overwriting a newer read.
    touch()
    await cancelRequest(request)
    if (!disposed) touch()
  }

  async function cancel() {
    if (disposed) return
    if (!channels.size) {
      if (snapshot().running) touch()
      return
    }
    const cancelled = [...channels.keys()].map(detachChannel).filter((request): request is ChannelRequest => request !== null)
    touch()
    await Promise.all(cancelled.map((request) => cancelRequest(request)))
    if (!disposed) touch()
  }

  function dispose() {
    if (disposed) return
    disposed = true
    offConfig?.()
    offGraphic?.()
    graphic?.dispose()
    stopConflictRender()
    for (const request of channels.values()) {
      request.off?.()
      request.off = null
    }
    channels.clear()
    actionOff?.()
    actionOff = null
    actionHandle = null
    actionBusy = false
    store.dispose()
  }

  return {
    graphic,
    getSnapshot: () => store.getSnapshot(),
    subscribe: (listener: () => void) => store.subscribe(listener),
    start,
    setTarget,
    setMessage: (message: string) => { if (!disposed) patch({ message }) },
    runStatus: () => { loadStatus() },
    runCommit: () => runAction('commit', { message: snapshot().message }),
    runInit: (options?: { initialBranch?: string; remoteUrl?: string; remoteName?: string }) =>
      runAction('init', {
        ...(options?.initialBranch ? { initial_branch: options.initialBranch } : {}),
        ...(options?.remoteUrl ? { remote_url: options.remoteUrl } : {}),
        ...(options?.remoteName ? { remote_name: options.remoteName } : {}),
      }),
    runClone,
    pickCloneFolder: async () => (commandsApi?.pickFolder ? commandsApi.pickFolder() : null),
    openExternalUrl: async (url: string) => { if (commandsApi?.openUrl) await commandsApi.openUrl(url) },
    bindRemote,
    runRemote: (options: { op: 'list' | 'add' | 'set_url' | 'remove'; name?: string; url?: string }) =>
      runAction('remote', {
        op: options.op,
        ...(options.name ? { name: options.name } : {}),
        ...(options.url ? { url: options.url } : {}),
      }),
    runBranch: (options: { op: 'list' | 'create' | 'checkout'; name?: string; startPoint?: string; checkout?: boolean }) =>
      runAction('branch', {
        op: options.op,
        ...(options.name ? { name: options.name } : {}),
        ...(options.startPoint ? { start_point: options.startPoint } : {}),
        ...(options.checkout !== undefined ? { checkout: options.checkout } : {}),
      }, { onCompleted: () => { loadBranches() } }),
    loadBranches,
    runFetch: (options?: { remote?: string; prune?: boolean }) =>
      runAction('fetch', {
        remote: options?.remote ?? '',
        ...(options?.prune ? { prune: true } : {}),
      }),
    runPull: (options?: { strategy?: 'merge' | 'rebase'; remote?: string; branch?: string }) =>
      runAction('pull', {
        strategy: options?.strategy ?? 'merge',
        ...(options?.remote ? { remote: options.remote } : {}),
        ...(options?.branch ? { branch: options.branch } : {}),
      }, { onCompleted: (task) => { if (task.state === 'succeeded') void syncHostAfterRepoUpdate() } }),
    runPush: (options?: { remote?: string; branch?: string; setUpstream?: boolean }) =>
      runAction('push', {
        ...(options?.remote ? { remote: options.remote } : {}),
        ...(options?.branch ? { branch: options.branch } : {}),
        ...(options?.setUpstream ? { set_upstream: true } : {}),
      }),
    runMerge: (options: { op?: 'start' | 'continue' | 'abort'; ref?: string; message?: string }) =>
      runAction('merge', {
        op: options.op ?? 'start',
        ...(options.ref ? { ref: options.ref } : {}),
        ...(options.message ? { message: options.message } : {}),
      }, {
        onCompleted: (task) => {
          if (task.state === 'succeeded' && (options.op ?? 'start') !== 'abort') void syncHostAfterRepoUpdate()
        },
      }),
    runRebase: (options: { op?: 'start' | 'continue' | 'abort' | 'skip'; onto?: string }) =>
      runAction('rebase', {
        op: options.op ?? 'start',
        ...(options.onto ? { onto: options.onto } : {}),
      }, {
        onCompleted: (task) => {
          if (task.state === 'succeeded' && (options.op ?? 'start') !== 'abort') void syncHostAfterRepoUpdate()
        },
      }),
    runPullRequest,
    runOneClickPush,
    loadConflictItems,
    selectConflictItem,
    chooseConflictVersion,
    chooseAllConflictVersions,
    setConflictCanvas,
    changeConflictGraphicView,
    retryConflictSource,
    applyConflictResolutions,
    abortConflictOperation,
    selectedLibrary: () => {
      const current = snapshot()
      return current.libraries.find((lib) => componentBase(lib) === current.target) ?? null
    },
    selectTab,
    setHistoryRange,
    setFind,
    setScrollTop,
    selectCommit,
    openFile,
    closeFile,
    setParentIndex,
    refresh,
    refreshHistory,
    refreshDiff,
    loadMore,
    retryDetail,
    retryFile,
    cancel,
    cancelChannel,
    dispose,
  }
}

export type GitModel = ReturnType<typeof createGitModel>

/** Shared directory of a component library, used as the Git working tree. */
export function componentBase(library: Pick<ComponentLibrary, 'symbolPath' | 'footprintPath'>): string {
  const symbol = (library.symbolPath || '').replace(/[\\/]+$/, '')
  const footprint = (library.footprintPath || '').replace(/[\\/]+$/, '')
  if (!symbol) return footprint
  if (!footprint) return symbol
  const separator = symbol.includes('\\') ? '\\' : '/'
  const a = symbol.split(/[\\/]+/), b = footprint.split(/[\\/]+/)
  let matched = 0
  while (matched < a.length && matched < b.length && a[matched].toLowerCase() === b[matched].toLowerCase()) matched++
  const base = a.slice(0, matched).join(separator)
  return matched <= 1 || /^[A-Za-z]:$/.test(base) ? symbol : base
}
