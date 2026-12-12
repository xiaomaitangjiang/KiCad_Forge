import type { LibraryScope } from './api-requests.ts'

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
export interface SuggestedMatch {
  symbol_id?: string
  symbol: string
  library_id?: string
  library_name?: string
  component_library_id?: string
  pin_count?: number
  footprint_id?: string
  footprint: string
  footprint_ref?: string
  pad_count?: number
  score?: number
  matched_rule_id?: string
  reasons?: string[]
  footprint_status?: string
  locked?: boolean
}
export interface FootprintMatchingWeights {
  ki_fp_filter: number
  rule_match: number
  package_token: number
  pin_count_exact: number
  name_similarity: number
  same_component_library: number
}
export interface FootprintMatchingSettings {
  min_score: number
  top_k_per_symbol: number
  use_ki_fp_filters: boolean
  allow_ep_pad_delta: number
  weights: FootprintMatchingWeights
}
export interface FootprintMatchingException {
  id: string
  enabled: boolean
  field: string
  key: string
  pin_count: number
  target_footprint: string
}
export interface FootprintPackageAlias {
  id: string
  enabled: boolean
  canonical: string
  patterns: string[]
  prefer_footprint_libs: string[]
  footprint_prefix: string
}
export interface FootprintRuleCondition {
  component_types: string[]
  pin_count_min: number
  pin_count_max: number
  field: string
  pattern: string
  case_sensitive: boolean
}
export interface FootprintMatchingRule {
  id: string
  enabled: boolean
  priority: number
  when: FootprintRuleCondition
  prefer_footprint_libs: string[]
  footprint_pattern: string
  exclude_pattern: string
  score_boost: number
}
export interface FootprintMatchingConfig {
  schema_version: number
  revision: number
  settings: FootprintMatchingSettings
  exceptions: FootprintMatchingException[]
  package_aliases: FootprintPackageAlias[]
  rules: FootprintMatchingRule[]
}
export interface FootprintMatchingState {
  ok: boolean
  loaded: boolean
  healthy: boolean
  revision: number
  path: string
  load_error: string
  config: FootprintMatchingConfig | null
  error?: string
}
export interface ActionReceipt { ok: boolean; error?: string; id?: string; references?: number; deleted_file?: boolean }
export interface AppInfo { version: string; log_dir?: string }

export interface ClassificationRow {
  symbol_id?: string
  library_id?: string
  component_library_id?: string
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
  scopeKey?: string
  scopeLabel?: string
  scopeParams?: LibraryScope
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
