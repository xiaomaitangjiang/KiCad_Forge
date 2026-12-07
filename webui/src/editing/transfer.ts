export interface TransferItem {
  uuid?: string
  kf_id?: string
  name: string
  library_id?: string
  library_name?: string
  source_path?: string
  source_digest?: string
  dependency?: boolean
  sexpr?: string
}
export interface Envelope { items: TransferItem[]; summary?: string }
export interface Conflict { name: string; reason?: string }
export interface EditPlan {
  conflicts?: (Conflict | string)[]
  target?: { library_id?: string; digest?: string }
  warnings?: string[]
  noop?: boolean
}
interface EditTarget {
  target_library_id: string
  operation_id: string
  dry_run: boolean
  renames: Record<string, string>
  target_digest?: string
}
export interface PasteBody extends EditTarget { items: TransferItem[]; token?: never }
export interface MoveBody extends EditTarget { token: string; items?: TransferItem[] }
export type EditBody = PasteBody | MoveBody

export interface EditRequestOptions {
  targetId: string
  operationId: string
  dryRun: boolean
  renames?: Record<string, string>
  targetDigest?: string
}
export interface EditReceipt {
  ok: boolean
  error?: string
  code?: string
  plan?: EditPlan
  [key: string]: unknown
}

export function readEditReceipt(value: unknown): EditReceipt {
  if (!value || typeof value !== 'object' || !('ok' in value) || typeof value.ok !== 'boolean')
    throw new TypeError('Invalid edit receipt')
  if ('error' in value && typeof value.error !== 'string') throw new TypeError('Invalid edit error')
  if ('plan' in value && value.plan != null) {
    const plan = value.plan
    if (typeof plan !== 'object' ||
        ('conflicts' in plan && (!Array.isArray(plan.conflicts) || !plan.conflicts.every(c =>
          typeof c === 'string' || (c && typeof c.name === 'string' && (c.reason == null || typeof c.reason === 'string'))))) ||
        ('warnings' in plan && (!Array.isArray(plan.warnings) || !plan.warnings.every(w => typeof w === 'string'))))
      throw new TypeError('Invalid edit plan')
  }
  return value as EditReceipt
}

export interface HistoryEntry { kind: string; count: number }
export interface HistorySnapshot {
  ok: boolean; error?: string; can_undo: boolean; can_redo: boolean
  undo?: HistoryEntry; redo?: HistoryEntry; entries?: HistoryEntry[]
}
export interface HistoryReceipt {kind?: string; count?: number; restored?: {uuid: string}[]}
export interface CutReceipt extends Envelope {ok: boolean; token: string; error?: string; code?: string}
