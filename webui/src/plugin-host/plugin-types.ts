export interface Identity {id: string; version?: string}
export interface HostDiagnostic {
  code: string; message: string; severity?: string; detail?: unknown; plugin?: string | null
  slot?: string; localId?: string | null; entry?: string
}
export interface Schema {
  type?: string; properties?: Record<string, Schema>; required?: string[]
  default?: unknown; enum?: unknown[]; schema?: Schema
  title?: string; title_zh?: string; title_en?: string
  description?: string; description_zh?: string; description_en?: string
  enumLabels?: Record<string, string | { zh?: string; en?: string }>
}
export interface Requirement {contract: string; range?: string; perPluginOnly?: boolean}
export interface Descriptor {
  id: string; name: string; version: string; enabled?: boolean; revision?: number; icon_url?: string
  config?: Schema; engines?: {sdk?: string}
  frontend?: {entry_url?: string; version?: string; styles?: string[]; requires?: Requirement[]; provides?: {contract: string; version: string}[]}
  actions?: {protocol?: string; id: string; analyze_action?: string}[]
}
