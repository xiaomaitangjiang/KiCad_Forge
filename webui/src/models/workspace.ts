export interface SymbolLibrary {
  id: string
  name: string
  component_library_id: string
  file_path?: string
  locked?: boolean
}
export interface ComponentLibrary {
  id: string
  name: string
  symbol_path?: string
  footprint_path?: string
  model_3d_path?: string
  locked?: boolean
  is_default?: boolean
  is_protected?: boolean
}
export interface WorkspaceSettings extends Record<string, unknown> {
  active_component_library?: string
  write_kf_id_to_file?: boolean
}
export interface InstalledPlugin {
  id: string
  name: string
  version: string
  enabled: boolean
  status: string
  icon_url?: string
  description?: string
}
export interface Issue {
  id?: string
  entity_kind?: 'symbol' | 'footprint' | 'model' | string
  symbol_id?: string
  symbol?: string
  library_id?: string
  library_name?: string
  component_library_id?: string
  issue_type?: string
  severity?: string
  issue?: string
  message?: string
  suggested_fix?: string
}
export interface SuggestedMatch { symbol: string; footprint: string; score?: number; footprint_id?: string }
export interface ActionReceipt { ok: boolean; error?: string; id?: string; references?: number; deleted_file?: boolean }
export interface AppInfo { version: string; log_dir?: string }

export interface ClassificationRow {
  symbol_id?: string
  name: string
  status: string
  write_status?: string
  is_protected?: boolean
  reason?: string
  write_reason?: string
  type?: string
  type_id?: string
  candidate_type_id?: string
}
export interface ClassificationCounts {
  total: number
  matched: number
  type_updated?: number
  protected_count?: number
  unmatched?: number
  conflicts?: number
  input_too_long?: number
  evaluation_limited?: number
  evaluation_errors?: number
  source_changed?: number
  cas_skipped?: number
  out_of_scope?: number
  deleted?: number
  rolled_back?: number
  not_attempted?: number
}
export interface ClassificationResult extends Partial<ClassificationCounts> {
  summary?: ClassificationCounts
  details?: ClassificationRow[]
  results?: ClassificationRow[]
  scopeLabel?: string
  error?: string
}
export interface RefreshResult {
  status: string
  discarded?: boolean
  details?: { source: string; status?: string; error?: string; errorMessage?: unknown }[]
}

export interface DuplicateMember {
  id: string; name: string; library_id: string; component_library_id?: string
  component_library_name?: string; library_name?: string
  lcsc_id?: string; manufacturer?: string; mpn?: string; footprint?: string
  pin_count: number; remaining_pins: number
  pins?: { number: string; name: string; electrical_type: string; x?: number; y?: number }[]
}
export interface DuplicateGroup {
  index: number; key: string; evidence: string; differences: string[]; members: DuplicateMember[]
  member_offset: number; member_count: number; member_page_size: number
}
export interface DuplicateReport {
  scan_id: string; instance_id: string; data_revision: number
  symbols: number; group_count: number; unchecked_count: number; groups: DuplicateGroup[]
  offset: number; page_size: number
}
