import type { ConfigPatch, LibraryMutation, TypeMutation, SaveMatchingRequest, PreviewMatchingRequest, ApplyMatchingRequest, LibraryScope } from './models/api-requests.ts'
import type { PasteBody, MoveBody } from './editing/transfer.ts'
import type { Envelope, CutReceipt, HistorySnapshot, HistoryReceipt } from './editing/transfer.ts'
import type { ActionReceipt, AppInfo, DuplicateReport, DuplicateGroup, ComponentLibrary, FootprintMatchingConfig, FootprintMatchingState, InstalledPlugin, Issue, SuggestedMatch, SymbolLibrary, WorkspaceSettings } from './models/workspace.ts'
import { readEditReceipt } from './editing/transfer.ts'
import { parsePage, parseRow, parseVerification } from './models/symbol-response.ts'
import type { PageRequest, VerifyRequest } from './models/symbol-response.ts'

type Options = RequestInit & { silent?: boolean }
type LoadingCallback = (busy: boolean) => void

const BASE = '/api'

let loadingCb: LoadingCallback | null = null
export function setLoadingCallback(cb: LoadingCallback | null) { loadingCb = cb }

/// 结构化错误：区分网络失败、HTTP 失败与响应解析失败，
/// 并保留服务端给出的原因 —— 统一压成 "Network error" 会让
/// 「被拒绝的写入」和「断网」看起来一模一样。
function requestError(message: string, kind: string, extra = {}) {
  const error = new Error(message)
  return Object.assign(error, { kind }, extra)
}

async function request<T = unknown>(url: string, opts: Options = {}): Promise<T> {
  // 布局保存这类后台写入不该点亮全局加载条；silent 只跳过指示器，不改请求语义。
  const { silent = false, ...fetchOptions } = opts
  if (!silent) loadingCb?.(true)
  let response
  try {
    response = await fetch(`${BASE}${url}`, fetchOptions)
  } catch (cause) {
    if (!silent) loadingCb?.(false)
    throw requestError('Network error', 'network', { cause })
  }
  if (!silent) loadingCb?.(false)

  if (!response.ok) {
    // 服务端的失败原因通常放在 JSON 的 error 字段里，别丢
    let detail = ''
    let payload: unknown
    try { payload = await response.json(); if (payload && typeof payload === 'object' && 'error' in payload && typeof payload.error === 'string') detail = payload.error } catch { /* 无 JSON 体 */ }
    throw requestError(detail || `HTTP ${response.status}`, 'http',
      { status: response.status, detail, payload })
  }

  try {
    return await response.json()
  } catch (cause) {
    throw requestError('Invalid JSON response', 'parse', { cause })
  }
}

export function asApiError(cause: unknown) {
  const error = cause instanceof Error ? cause : new Error(String(cause))
  return error as Error & { kind?: string; code?: string; status?: number; payload?: Record<string, unknown> }
}

type ScanPage = { scan_id: string; offset: number }
function duplicateScanPage(params: ScanPage & { group: number }, signal?: AbortSignal): Promise<{group: DuplicateGroup}>
function duplicateScanPage(params: ScanPage, signal?: AbortSignal): Promise<DuplicateReport>
function duplicateScanPage(params: ScanPage & {group?: number}, signal?: AbortSignal) {
  const query = new URLSearchParams(Object.entries(params).map(([key, value]) => [key, String(value)]))
  return request<DuplicateReport | {group: DuplicateGroup}>(`/duplicate-symbols?${query}`, { signal, silent: true })
}

export const api = {
  status: (signal?: AbortSignal) => request('/status', { signal }),
  graphics: (path: string, body: unknown, signal?: AbortSignal) => request('/graphics/' + path, {
    method: 'POST', headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body), signal, silent: true,
  }),
  symbols: (q: string, lib?: string) => request(`/symbols?${q ? 'q=' + encodeURIComponent(q) : ''}${lib ? '&library=' + encodeURIComponent(lib) : ''}`),
  symbolPage: (query: PageRequest, signal?: AbortSignal) => {
    const params = new URLSearchParams({ format: 'page' })
    for (const [key, value] of Object.entries(query)) {
      if (value !== '' && value !== undefined && value !== null) params.set(key, String(value))
    }
    return request(`/symbols?${params}`, { signal, silent: true }).then(data => parsePage(data, query))
  },
  verifySymbolSelection: (body: VerifyRequest, signal?: AbortSignal) => request('/symbols/verify-selection', {
    method: 'POST', body: JSON.stringify(body), signal, silent: true,
  }).then(parseVerification),
  symbol: (id: string, signal?: AbortSignal) => request(`/symbols/${encodeURIComponent(id)}`, { signal }).then(parseRow),
  // 宿主只读导出：返回所选符号的完整顶层 S-expression 与来源摘要（ED-030）
  exportSymbols: (ids: string[]) => request<Envelope>('/editing/export', { method: 'POST', body: JSON.stringify({ ids }) }),
  // 对象粘贴：dry_run 只预检（目标摘要/冲突/依赖），false 才走一次 SourceMutation 提交（ED-031/032/035）
  pasteSymbols: (body: PasteBody) => request('/editing/paste', { method: 'POST', body: JSON.stringify(body) }).then(readEditReceipt),
  // 剪切意图：宿主发一次性 token，不删源；粘贴/移动成功才移除源（ED-040/041）
  cutSymbols: (ids: string[]) => request<CutReceipt>('/editing/cut', { method: 'POST', body: JSON.stringify({ ids }) }),
  clearCut: (token: string) => request('/editing/cut/clear', { method: 'POST', body: JSON.stringify({ token }) }),
  // 跨库移动：dry_run 预检，false 才在一次 SourceMutation 中提交源移除+目标插入（ED-041..045）
  moveSymbols: (body: MoveBody) => request('/editing/move', { method: 'POST', body: JSON.stringify(body) }).then(readEditReceipt),
  // 会话历史：只订阅可用状态与动作标签，不做轮询（ED-050..056）
  history: () => request<HistorySnapshot>('/editing/history'),
  undoEdit: () => request<HistoryReceipt>('/editing/history/undo', { method: 'POST', body: '{}' }),
  redoEdit: () => request<HistoryReceipt>('/editing/history/redo', { method: 'POST', body: '{}' }),
  libraries: () => request<SymbolLibrary[]>('/libraries'),
  createLibrary: (name: string) => request<ActionReceipt>('/libraries', { method: 'POST', body: JSON.stringify({ name }) }),
  // delete_file=false → unregister only (the .kicad_sym file on disk stays)
  deleteLibrary: (id: string, deleteFile = true) => request<ActionReceipt>('/libraries', { method: 'POST', body: JSON.stringify({ action: 'delete', id, delete_file: deleteFile }) }),
  deleteSymbol: (id: string) => request<ActionReceipt>('/libraries', { method: 'POST', body: JSON.stringify({ action: 'delete_symbol', id }) }),
  plugins: () => request<InstalledPlugin[]>('/plugins'),
  classify: (scope: LibraryScope = {}) => request('/classify', { method: 'POST', body: JSON.stringify(scope) }),
  scanDuplicates: (scope: LibraryScope, signal?: AbortSignal) => request<DuplicateReport>('/duplicate-symbols/scan', {
    method: 'POST', body: JSON.stringify(scope), signal, silent: true,
  }),
  duplicateScanPage,
  check: (scope: LibraryScope & { include_orphans?: boolean } = {}) => request<Issue[]>('/check', {
    method: 'POST',
    body: JSON.stringify(scope),
  }),
  autoMatch: (body: LibraryScope & { limit?: number; min_score?: number } = {}, signal?: AbortSignal) => request<SuggestedMatch[]>('/automatch', {
    method: 'POST',
    body: JSON.stringify(body),
    signal,
  }),
  footprintMatching: (signal?: AbortSignal) => request<FootprintMatchingState>('/footprint-matching', { signal }),
  saveFootprintMatching: (body: { config: FootprintMatchingConfig; expected_revision: number }) =>
    request<{ ok: boolean; revision?: number; error?: string }>('/footprint-matching', {
      method: 'POST',
      body: JSON.stringify(body),
    }),
  reloadFootprintMatching: (signal?: AbortSignal) => request<FootprintMatchingState>('/footprint-matching/reload', {
    method: 'POST',
    body: '{}',
    signal,
  }),
  previewFootprintMatching: (body: Record<string, unknown>, signal?: AbortSignal) =>
    request<{ ok: boolean; matches: SuggestedMatch[]; error?: string }>('/footprint-matching/preview', {
      method: 'POST',
      body: JSON.stringify(body),
      signal,
    }),
  loadConfig: () => request<WorkspaceSettings>('/config'),
  saveConfig: (s: ConfigPatch, opts: Options = {}) => request<ActionReceipt>('/config', { ...opts, method: 'POST', body: JSON.stringify(s) }),
  compTypes: () => request('/component-types'),
  typeMatching: (signal?: AbortSignal) => request('/component-type-matching', { signal }),
  saveTypeMatching: (body: SaveMatchingRequest) => request<{ok: boolean; revision: number; error?: string}>('/component-type-matching', { method: 'POST', body: JSON.stringify(body) }),
  reloadTypeMatching: (signal?: AbortSignal) => request('/component-type-matching/reload', { method: 'POST', body: '{}', signal }),
  previewTypeMatching: (body: PreviewMatchingRequest, signal?: AbortSignal) => request('/component-type-matching/preview', { method: 'POST', body: JSON.stringify(body), signal }),
  applyTypeMatching: (body: ApplyMatchingRequest) => request('/component-type-matching/apply', { method: 'POST', body: JSON.stringify(body) }),
  // 类型保存：body 就是真实请求体（省略的字段 = 服务端保持原值）——
  // 编辑只提交真正变化的字段，空 name 仅在明确提交时发送
  saveComponentType: (body: TypeMutation) => request<ActionReceipt>('/component-types', { method: 'POST', body: JSON.stringify(body) }),
  resetDb: () => request<ActionReceipt & { message: string }>('/db/reset', { method: 'POST', body: JSON.stringify({ confirm: true }) }),
  pickFolder: () => request<{ ok?: boolean; path?: string; error?: string }>('/pick-folder', { method: 'POST' }),
  appInfo: () => request<AppInfo>('/app-info'),
  openLogDir: () => request<ActionReceipt>('/open-log-dir', { method: 'POST' }),
  openUrl: (url: string) => request<ActionReceipt>('/open-url', { method: 'POST', body: JSON.stringify({ url }) }),
  importDir: (dir: string) => request(`/import?dir=${encodeURIComponent(dir)}`, { method: 'POST' }),
  compLibraries: () => request<ComponentLibrary[]>('/component-libraries'),
  componentSymbolLibraries: (id: string) => request<{can_create: boolean; case_sensitive?: boolean; libraries: SymbolLibrary[]}>(`/component-libraries/${encodeURIComponent(id)}/symbol-libraries`),
  saveCompLibrary: (body: LibraryMutation) => request<ActionReceipt & {imported_symbols?: number; imported_footprints?: number}>('/component-libraries', { method: 'POST', body: JSON.stringify(body) }),
  getBinding: (symbolId: string, options?: Options) => request(`/symbols/${encodeURIComponent(symbolId)}/binding`, options),
  symbolMatches: (symbolId: string, options?: Options) => request(`/symbols/${encodeURIComponent(symbolId)}/matches`, { ...options, method: 'POST' }),
  bindFootprint: (symbolId: string, fpId: string) => request(`/symbols/${encodeURIComponent(symbolId)}/bind-footprint`, { method: 'POST', body: JSON.stringify({ footprint_id: fpId }) }),
  bindModel: (fpId: string, modelId: string) => request(`/footprints/${encodeURIComponent(fpId)}/bind-model`, { method: 'POST', body: JSON.stringify({ model_id: modelId }) }),
  searchFootprints: (
    q: string,
    near?: string,
    options?: Options & {
      library?: string
      component_library_id?: string
      pad_count?: number
      pad_tolerance?: number
      available_only?: boolean
      limit?: number
    },
  ) => {
    const { library, component_library_id, pad_count, pad_tolerance, available_only, limit, ...fetchOpts } = options || {}
    const params = new URLSearchParams()
    params.set('q', q)
    if (near) params.set('near', near)
    if (library) params.set('library', library)
    if (component_library_id) params.set('component_library_id', component_library_id)
    if (pad_count != null && pad_count > 0) params.set('pad_count', String(pad_count))
    if (pad_tolerance != null) params.set('pad_tolerance', String(pad_tolerance))
    if (available_only) params.set('available_only', 'true')
    if (limit != null) params.set('limit', String(limit))
    return request(`/footprints/search?${params}`, fetchOpts)
  },
  listFootprintLibraries: (componentLibraryId?: string, options?: Options) => {
    const params = new URLSearchParams()
    if (componentLibraryId) params.set('component_library_id', componentLibraryId)
    const qs = params.toString()
    return request<string[]>(`/footprints/libraries${qs ? `?${qs}` : ''}`, { silent: true, ...options })
  },
  searchModels: (
    q: string,
    near?: string,
    options?: Options & {
      format?: string
      component_library_id?: string
      available_only?: boolean
      limit?: number
    },
  ) => {
    const { format, component_library_id, available_only, limit, ...fetchOpts } = options || {}
    const params = new URLSearchParams()
    params.set('q', q)
    if (near) params.set('near', near)
    if (format) params.set('format', format)
    if (component_library_id) params.set('component_library_id', component_library_id)
    if (available_only) params.set('available_only', 'true')
    if (limit != null) params.set('limit', String(limit))
    return request(`/models/search?${params}`, fetchOpts)
  },
}
