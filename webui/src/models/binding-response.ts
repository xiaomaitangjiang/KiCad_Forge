import type { SymbolRow } from './symbol-response.ts'

export type Binding = Omit<Partial<SymbolRow>, 'id'>
export interface Candidate extends Binding {
  id: string
  name?: string
  library?: string
  format?: string
  pad_count?: number
}
export interface Match extends Binding { footprint_id: string; footprint_ref?: string; pad_count?: number; score?: number }
export interface WriteReceipt { ok: boolean; error?: string }

function object(value: unknown): Record<string, unknown> {
  if (!value || typeof value !== 'object' || Array.isArray(value)) throw new Error('Invalid binding response')
  const result = value as Record<string, unknown>
  if (result.ok === false && typeof result.error === 'string') throw new Error(result.error)
  return result
}
export function bindingResponse(value: unknown): Binding {
  const result = object(value)
  for (const key of ['footprint', 'footprint_status', 'footprint_reason', 'footprint_reference',
    'footprint_name', 'footprint_id', 'model_id', 'model_name', 'model_status', 'model_reason']) {
    if (result[key] !== undefined && typeof result[key] !== 'string') throw new Error('Invalid binding response')
  }
  return result
}
export function candidates(value: unknown): Candidate[] {
  if (!Array.isArray(value)) { object(value); throw new Error('Invalid candidate response') }
  return value.map(entry => {
    const item = object(entry)
    bindingResponse(item)
    if (typeof item.id !== 'string' || !item.id || (item.name !== undefined && typeof item.name !== 'string')
        || (item.pad_count != null && typeof item.pad_count !== 'number')
        || (item.format != null && typeof item.format !== 'string')) throw new Error('Invalid candidate response')
    return item as unknown as Candidate
  })
}
export function matches(value: unknown): Match[] {
  if (!Array.isArray(value)) { object(value); throw new Error('Invalid matches response') }
  return value.map(entry => {
    const item = object(entry)
    if (typeof item.footprint_id !== 'string' || (item.footprint !== undefined && typeof item.footprint !== 'string')
        || (item.score != null && typeof item.score !== 'number')) throw new Error('Invalid matches response')
    return item as unknown as Match
  })
}
export function writeReceipt(value: unknown): WriteReceipt {
  if (value && typeof value === 'object' && 'ok' in value && typeof value.ok === 'boolean')
    return { ...value, ok: value.ok, error: 'error' in value && typeof value.error === 'string' ? value.error : undefined }
  throw new Error('Invalid binding response')
}
