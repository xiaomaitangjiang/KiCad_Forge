import type { TypeMap } from './typeMetadata.ts'
import type { LibraryScope } from '../models/api-requests.ts'
import type { ClassificationRow } from '../models/workspace.ts'

export type MatchKind = 'rules' | 'exceptions'
export interface MatchingEntry {
  id: string; field: string; type_id: string; enabled: boolean
  pattern?: string; priority?: number | ''; case_sensitive?: boolean; key?: string
}
export interface MatchingConfig {
  schema_version: 1; revision: number; rules: MatchingEntry[]; exceptions: MatchingEntry[]
}
type Params = Record<string, unknown>
export type MatchingMessage = string | {key: string; params: Params}
export interface Evidence {
  id: string; field: string; source: string; type_id: string; priority: number; text: string
}
export interface SamplePreview {
  mode: 'sample'; ok: true; source: string; revision: number; status: string
  type_id: string; reason: string; structured_evidence: Evidence[]
}
export interface MatchingReport {
  mode?: 'database'; ok: boolean; error?: string
  scopeKey?: string; scopeLabel?: string; scopeParams?: LibraryScope
  summary: Record<string, number> & {total: number; matched: number}
  details: (Partial<ClassificationRow> & { status: string; name: string; structured_evidence: Evidence[]; sample?: Record<string, string> })[]
  instance_id?: string; data_revision?: number
}
type Sample = Record<string, {provided: boolean; text: string}>
export const isObject = (value: unknown): value is Record<string, unknown> =>
  value !== null && typeof value === 'object' && !Array.isArray(value)
// 只校验传输结构与输入；匹配和正则编译始终交给宿主。
export const MATCH_FIELDS = ['name', 'value', 'model', 'reference', 'description', 'keywords']
export const FIELD_LABELS = { name: '名称', value: '值', model: '型号 / MPN', reference: 'Reference', description: '描述', keywords: '关键词' }
const object = isObject
const revision = (value: unknown): value is number => typeof value === "number" && Number.isSafeInteger(value) && value >= 0
const bytes = (value: string) => new TextEncoder().encode(value).length

// 消息只存稳定键与插值；渲染时翻译，不把语言绑定到请求回调或草稿会话。
const ERROR_TEXT: Record<string, string> = {
  invalidConfig: '匹配配置格式无效', tooManyEntries: '每类规则最多 500 条',
  invalidEntry: '匹配条目格式无效或 ID 重复', invalidRule: '正则模式或优先级无效（优先级须为 int32 整数）',
  invalidException: '精确特例原文须为 1–4096 字节', invalidRead: '匹配配置读取结果无效',
  invalidHealth: '匹配配置健康状态无效', noConfig: '尚无可用配置，请修复配置后重新加载',
}
export const matchingMessage = (key: string, params: Params = {}) => ({ key: `matching.${key}`, params })
export function translateMatchingMessage(value: unknown, t: (key: string, options?: Params) => string) {
  return object(value) && typeof value.key === 'string'
    ? t(value.key, object(value.params) ? value.params : {}) : typeof value === 'string' ? value : ''
}
export function matchingError(key: string, params: Params = {}) {
  return Object.assign(new Error(ERROR_TEXT[key] || key), {matchingMessage: matchingMessage(`errors.${key}`, params)})
}
export function matchingErrorMessage(cause: unknown): MatchingMessage {
  if (object(cause)) {
    const msg = cause.matchingMessage
    if (object(msg) && typeof msg.key === 'string' && object(msg.params)) return {key: msg.key, params: msg.params}
    if (cause.kind === 'network') return matchingMessage('errors.network')
    if (cause.kind === 'parse') return matchingMessage('errors.invalidJson')
    if (typeof cause.message === 'string') return cause.message
  }
  return String(cause)
}

export function configFrom(value: unknown): MatchingConfig {
  if (!object(value) || value.schema_version !== 1 || !revision(value.revision)
      || !Array.isArray(value.rules) || !Array.isArray(value.exceptions)) throw matchingError('invalidConfig')
  const ids = new Set()
  for (const [kind, rows] of [['rules', value.rules], ['exceptions', value.exceptions]] as const) {
    if (rows.length > 500) throw matchingError('tooManyEntries')
    for (const row of rows) {
      if (!object(row) || typeof row.id !== 'string' || !row.id || ids.has(row.id)
          || typeof row.field !== 'string' || !MATCH_FIELDS.includes(row.field) || typeof row.enabled !== 'boolean'
          || typeof row.type_id !== 'string' || !row.type_id) throw matchingError('invalidEntry', { entryId: row?.id })
      ids.add(row.id)
      if (kind === 'rules') {
        if (typeof row.pattern !== 'string' || bytes(row.pattern) > 512
            || typeof row.case_sensitive !== 'boolean' || typeof row.priority !== 'number' || !Number.isInteger(row.priority)
            || row.priority < -2147483648 || row.priority > 2147483647) throw matchingError('invalidRule', { entryId: row.id })
      } else if (typeof row.key !== 'string' || !row.key || bytes(row.key) > 4096) {
        throw matchingError('invalidException', { entryId: row.id })
      }
    }
  }
  // 仅传正式配置字段，GET 的状态和能力字段不混入 POST。
  return { schema_version: 1, revision: value.revision,
    rules: value.rules.map(({ id, field, pattern, priority, case_sensitive, enabled, type_id }) =>
      ({ id, field, pattern, priority, case_sensitive, enabled, type_id })),
    exceptions: value.exceptions.map(({ id, field, key, enabled, type_id }) => ({ id, field, key, enabled, type_id })) }
}

export function parseMatchingRead(value: unknown) {
  if (!object(value) || typeof value.ok !== 'boolean' || typeof value.has_snapshot !== 'boolean'
      || typeof value.load_error !== 'string') throw (object(value) && typeof value.error === 'string' && value.error ? new Error(value.error) : matchingError('invalidRead'))
  const config = value.has_snapshot ? configFrom(value) : null
  if (value.ok && (!config || value.load_error)) throw matchingError('invalidHealth')
  return { config, healthy: value.ok && !!config && !value.load_error,
    error: value.load_error || (typeof value.error === "string" && value.error) || (!config ? '尚无可用配置，请修复配置后重新加载' : ''),
    errorMessage: !value.load_error && !value.error && !config ? matchingMessage('errors.noConfig') : null,
    engine: value.engine, limits: object(value.limits) ? value.limits : undefined }
}

export function sameMatchingContent(a?: MatchingConfig | null, b?: MatchingConfig | null) {
  const content = (value: MatchingConfig) => ({
    rules: value.rules.map(({ id, field, pattern, priority, case_sensitive, enabled, type_id }) =>
      [id, field, pattern, priority, case_sensitive, enabled, type_id]),
    exceptions: value.exceptions.map(({ id, field, key, enabled, type_id }) => [id, field, key, enabled, type_id]),
  })
  return !!a && !!b && JSON.stringify(content(a)) === JSON.stringify(content(b))
}

export function emptySample(): Sample {
  return Object.fromEntries(MATCH_FIELDS.map(field => [field, { provided: false, text: '' }]))
}

export function sampleBody(sample: Sample) {
  return Object.fromEntries(MATCH_FIELDS.filter(field => sample[field]?.provided)
    .map(field => [field, sample[field].text]))
}

export function newMatchingEntry(kind: MatchKind): MatchingEntry {
  const common = { id: crypto.randomUUID(), field: 'name', type_id: '', enabled: true }
  return kind === 'rules' ? { ...common, pattern: '', priority: 0, case_sensitive: false } : { ...common, key: '' }
}

export function validateMatchingDraft(draft: unknown, typeMap?: TypeMap, messages = false) {
  try {
    const config = configFrom(draft)
    if (typeMap) {
      const missing = [...config.rules, ...config.exceptions].find(entry => !typeMap.has(entry.type_id))
      if (missing) return messages ? matchingMessage('errors.missingType', { id: missing.type_id, entryId: missing.id }) : `目标类型不存在：${missing.type_id}`
    }
    return ''
  } catch (cause) { return messages ? matchingErrorMessage(cause) : cause instanceof Error ? cause.message : String(cause) }
}

const COUNTS = ['total', 'protected_count', 'matched', 'unmatched', 'conflicts', 'input_too_long',
  'evaluation_limited', 'evaluation_errors', 'would_update', 'unchanged', 'type_updated', 'source_changed',
  'cas_skipped', 'deleted', 'rolled_back', 'not_attempted']
function matchingEvidence(value: unknown): value is Evidence[] {
  return Array.isArray(value) && value.every(item => object(item)
    && typeof item.source === 'string' && ['rule', 'exception'].includes(item.source) && typeof item.id === 'string' && !!item.id
    && typeof item.field === 'string' && MATCH_FIELDS.includes(item.field) && typeof item.text === 'string'
    && typeof item.priority === 'number' && Number.isInteger(item.priority) && item.priority >= -2147483648 && item.priority <= 2147483647
    && typeof item.type_id === 'string' && !!item.type_id)
}

export function isMatchingSamplePreview(value: unknown): value is SamplePreview {
  return object(value) && value.ok === true && value.mode === 'sample'
    && typeof value.source === 'string' && ['draft', 'saved'].includes(value.source) && revision(value.revision)
    && object(value.sample) && Object.entries(value.sample).every(([field, text]) => MATCH_FIELDS.includes(field) && typeof text === 'string')
    && typeof value.status === 'string' && Object.prototype.hasOwnProperty.call(MATCH_STATUS_LABELS, value.status)
    && typeof value.type_id === 'string' && typeof value.reason === 'string'
    && matchingEvidence(value.structured_evidence) && typeof value.load_error === 'string'
    && typeof value.saved_healthy === 'boolean'
}

function validCounts(counts: Record<string, unknown>) { return COUNTS.every(key => revision(counts[key])) }

export function isMatchingReport(value: unknown): value is MatchingReport {
  return object(value) && typeof value.ok === 'boolean' && object(value.summary)
    && revision(value.summary.revision) && validCounts(value.summary)
    && Array.isArray(value.details) && value.details.length <= 100
    && value.details.every(item => object(item) && typeof item.status === 'string'
      && typeof item.reason === 'string' && typeof item.name === 'string'
      && matchingEvidence(item.structured_evidence))
}

// 所有必要读取都实际发布，才可宣布界面同步完成；拒绝/坏回报不能视为成功。
export function committedRefreshOutcome(results: PromiseSettledResult<unknown>[], sources: readonly string[]) {
  const details = results.map((result, index) => {
    const value = result.status === 'fulfilled' && object(result.value) ? result.value : null
    const status: 'failed' | 'published' | 'superseded' = value?.status === 'published' || value?.status === 'superseded' ? value.status : 'failed'
    return { source: sources[index], status,
      error: result.status === 'rejected' ? String(result.reason?.message || result.reason)
        : String((object(value?.error) && value.error.message) || value?.error || (status === 'failed' ? '读取未能发布' : '')),
      ...(status === 'failed' && result.status !== 'rejected' && !value?.error
        ? { errorMessage: matchingMessage('errors.unpublished') } : {}) }
  })
  const status = details.every(item => item.status === 'published') ? 'published' as const
    : details.some(item => item.status === 'failed') ? 'failed' as const : 'superseded' as const
  return { status, details }
}

export const MATCH_STATUS_LABELS = { matched: '命中', unmatched: '未匹配', conflict: '类型冲突',
  input_too_long: '源字段超长', evaluation_limit: '匹配工作量超限', evaluation_error: '匹配引擎错误',
  source_changed: '源数据已变化', protected: '已分类，受保护' }
