import type { MatchingConfig } from '../lib/typeMatching.ts'

export interface LibraryScope { component_library_id?: string; library_id?: string }
type JsonValue = string | number | boolean | null | JsonValue[] | { [key: string]: JsonValue }
export interface ConfigPatch {
  active_component_library?: string
  write_kf_id_to_file?: boolean
  'workbench.layout.v1'?: string
  [key: string]: JsonValue | undefined
}

interface LibraryPaths { name?: string; symbol_path?: string; footprint_path?: string; model_3d_path?: string; enabled?: boolean }
export type LibraryMutation =
  | ({ action: 'add' } & LibraryPaths)
  | ({ action: 'update'; id: string; locked?: boolean } & LibraryPaths)
  | { action: 'remove'; id: string }
  | { action: 'import' }

interface TypeFields { name?: string; icon?: string; color?: string }
export type TypeMutation =
  | ({ action: 'add'; name: string } & TypeFields)
  | ({ action: 'update' | 'rename'; id: string } & TypeFields)
  | { action: 'remove'; id: string }

export interface SaveMatchingRequest { config: MatchingConfig; expected_revision: number }
export type PreviewMatchingRequest = { config: MatchingConfig } & (
  | (LibraryScope & { sample?: never })
  | { sample: Record<string, string>; component_library_id?: never; library_id?: never }
)
export type ApplyMatchingRequest = LibraryScope & { expected_revision: number }
