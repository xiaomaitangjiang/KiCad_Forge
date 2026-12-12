export type SymbolSortBy = 'name' | 'pins' | 'type' | 'footprint' | 'mpn' | 'status'
export type SymbolSortDir = 'asc' | 'desc'

export interface SymbolQuery {
  q: string
  library: string
  component_library_id: string
  type_id: string
  issue_only: boolean
  issue_type: string
  sort_by: SymbolSortBy
  sort_dir: SymbolSortDir
}

export interface PageRequest extends Partial<SymbolQuery> {
  offset: number
  limit: number
  fields?: 'ids'
  include_facets?: boolean
  locate_id?: string
}

const stringFields = [
  'name', 'value', 'mpn', 'library_id', 'component_library_id', 'type', 'type_id',
  'footprint', 'footprint_status', 'footprint_reason', 'footprint_reference', 'footprint_id',
  'footprint_resolved_reference', 'footprint_name', 'model_status', 'model_reason', 'model_id', 'model_name',
] as const
const booleanFields = ['locked', 'has_footprint', 'has_3d_model', 'is_power', 'footprint_exempt'] as const
export type SymbolRow = { id: string; pins?: number }
  & Partial<Record<typeof stringFields[number], string>>
  & Partial<Record<typeof booleanFields[number], boolean>>

export interface SymbolVersion {
  instance_id: string
  data_revision: number
  result_signature?: string
}
export interface TypeCount { type_id: string; count: number }
export interface Facets {
  workspace_total: number
  type_counts: TypeCount[]
  workspace_type_counts?: TypeCount[]
}

interface Page extends SymbolVersion {
  offset: number
  limit: number
  total: number
  located_index?: number | null
  facets?: Facets
}
export interface RowPage extends Page { items: SymbolRow[] }
export interface IdPage extends Page { ids: string[] }
export interface Verification extends SymbolVersion {
  matched_ids: string[]
  locked_ids?: string[]
  anchor_index: number | null
}
export interface VerifyRequest { query: SymbolQuery; ids: string[]; anchor_id?: string }

const record = (value: unknown): value is Record<string, unknown> =>
  typeof value === 'object' && value !== null && !Array.isArray(value)
const count = (value: unknown): value is number =>
  typeof value === 'number' && Number.isSafeInteger(value) && value >= 0
const id = (value: unknown): value is string => typeof value === 'string' && value.length > 0
const ids = (value: unknown): value is string[] => Array.isArray(value) && value.every(id)
const versioned = (value: Record<string, unknown>) => typeof value.instance_id === 'string'
  && count(value.data_revision) && (value.result_signature === undefined || typeof value.result_signature === 'string')

function row(value: unknown): value is SymbolRow {
  return record(value) && id(value.id) && (value.pins === undefined || count(value.pins))
    && stringFields.every(key => value[key] === undefined || typeof value[key] === 'string')
    && booleanFields.every(key => value[key] === undefined || typeof value[key] === 'boolean')
}

export function parseRow(value: unknown): SymbolRow {
  if (!row(value)) throw new TypeError('Invalid symbol response')
  return value
}

function typeCounts(value: unknown): value is TypeCount[] {
  return Array.isArray(value) && value.every(item => record(item) && typeof item.type_id === 'string' && count(item.count))
}

function facets(value: unknown): value is Facets {
  return record(value) && count(value.workspace_total) && typeCounts(value.type_counts)
    && (value.workspace_type_counts === undefined || typeCounts(value.workspace_type_counts))
}

export function parsePage(value: unknown, request: PageRequest & { fields: 'ids' }): IdPage
export function parsePage(value: unknown, request: PageRequest & { fields?: undefined }): RowPage
export function parsePage(value: unknown, request: PageRequest): IdPage | RowPage
export function parsePage(value: unknown, request: PageRequest): IdPage | RowPage {
  const needsSignature = Boolean(request.issue_only || request.issue_type || request.sort_by === 'status')
  if (!record(value) || !versioned(value) || !count(value.total) || !count(value.offset)
      || value.limit !== request.limit || (value.located_index != null && !count(value.located_index))
      || (needsSignature && typeof value.result_signature !== 'string')
      || ((request.include_facets || value.facets !== undefined) && !facets(value.facets))) {
    throw new TypeError('Invalid symbol page')
  }
  const values = request.fields === 'ids' ? value.ids : value.items
  if (!Array.isArray(values) || values.length !== Math.min(request.limit, Math.max(0, value.total - value.offset))
      || !(request.fields === 'ids' ? values.every(id) : values.every(row))) throw new TypeError('Invalid symbol page')
  return value as unknown as IdPage | RowPage
}

export function parseVerification(value: unknown): Verification {
  if (!record(value) || !versioned(value) || !ids(value.matched_ids)
      || (value.locked_ids !== undefined && !ids(value.locked_ids))
      || (value.anchor_index !== null && !count(value.anchor_index))) throw new TypeError('Invalid selection verification')
  return value as unknown as Verification
}
