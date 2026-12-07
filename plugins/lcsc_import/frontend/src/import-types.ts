import type { SymbolLibraryChoice } from '@kiforge/plugin-sdk'

export interface Candidate {
  id?: string; footprint_id?: string; name?: string; library?: string; score?: number; pad_count?: number
  footprint_status?: string; footprint_reason?: string
}
export type Choice = {mode: 'new'; id?: never} | {mode: 'reuse'; id?: string; footprint_id?: string; name?: string; library?: string}
export interface Library {
  id: string; name?: string; symbol_path?: string; footprint_path?: string
  locked?: boolean; enabled?: boolean; is_protected?: boolean
}
export interface Catalog {
  ok: true; libraries: {path: string; name: string}[]; canCreate: boolean; caseSensitive?: boolean
}
export interface Target {id: string; name: string; symbolPath: string; footprintPath: string; enabled: boolean; locked: boolean; isProtected: boolean}
export interface Device {id: string; symbolNames: string[]; footprintName: string; modelName: string; candidates: Candidate[]; droppedCandidates: number; warning: string}
export type ImportBody = { action: string; args?: Record<string, unknown>; lcsc_id?: string; target_component_library_id?: string;
  symbol_library_choice?: SymbolLibraryChoice; operation_id?: string; expected_target?: {name: string; symbol_path: string; footprint_path: string; enabled: boolean; locked: boolean; protected: boolean}; footprint_choice?: Choice; footprint_id?: string }
export interface ProviderResult {ok?: boolean; error?: string; code?: string; current_target?: Library; mode?: string; footprintReference?: string;
  footprint_reference?: string; reused_from?: string; lcsc_id?: string; symbol_names?: unknown; candidates?: unknown; footprint_name?: string; model_name?: string; warning?: string}
export interface PluginReply extends ProviderResult {plugin_result?: ProviderResult; uncertain?: boolean}
export function errorMessage(cause: unknown): string {
  if (cause && typeof cause === 'object' && 'message' in cause && typeof cause.message === 'string' && cause.message) {
    return cause.message
  }
  return String(cause)
}
export function uncertainFailure(cause: unknown) {
  const status = cause && typeof cause === 'object' && 'status' in cause ? cause.status : undefined
  return typeof status !== 'number' || !Number.isInteger(status) || status >= 500
}
