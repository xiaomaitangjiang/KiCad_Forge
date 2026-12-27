import { z } from 'zod'
import {
  TYPE_ICON_MAX_BYTES,
  changedTypeFields,
  iconByteLength,
  validateColorInput,
  validateIconInput,
  type ComponentType,
} from '../lib/typeMetadata.ts'

export interface LibraryEditValues {
  name: string
  symbol_path: string
  footprint_path: string
  model_3d_path: string
}

export function createLibraryEditSchema(requiredMessage: string) {
  return z.object({
    name: z.string().refine((value) => value.trim().length > 0, { message: requiredMessage }),
    symbol_path: z.string(),
    footprint_path: z.string(),
    model_3d_path: z.string(),
  })
}

export interface CreateSymbolLibraryValues {
  name: string
  symbol_path: string
  footprint_path: string
}

export function createSymbolLibrarySchema(requiredMessage: string) {
  return z.object({
    name: z.string().refine((value) => value.trim().length > 0, { message: requiredMessage }),
    symbol_path: z.string(),
    footprint_path: z.string(),
  })
}

export interface TypeEditorValues {
  name: string
  icon: string
  color: string
}

interface TypeSchemaOptions {
  editing: boolean
  entry?: ComponentType
  t: (key: string, params?: Record<string, unknown>) => string
}

export function createTypeEditorSchema({ editing, entry, t }: TypeSchemaOptions) {
  return z
    .object({
      name: z.string(),
      icon: z.string(),
      color: z.string(),
    })
    .superRefine((data, ctx) => {
      if (!data.name.trim()) {
        ctx.addIssue({
          code: 'custom',
          path: ['name'],
          message: t('types.required.name'),
        })
        return
      }
      if (!editing) {
        if (validateIconInput(data.icon)) {
          ctx.addIssue({
            code: 'custom',
            path: ['icon'],
            message: t('types.invalid.icon', { bytes: iconByteLength(data.icon), max: TYPE_ICON_MAX_BYTES }),
          })
          return
        }
        if (validateColorInput(data.color)) {
          ctx.addIssue({
            code: 'custom',
            path: ['color'],
            message: t('types.invalid.color'),
          })
        }
        return
      }
      const changes = changedTypeFields(entry ?? {}, data)
      if ('icon' in changes && validateIconInput(changes.icon)) {
        ctx.addIssue({
          code: 'custom',
          path: ['icon'],
          message: t('types.invalid.icon', { bytes: iconByteLength(changes.icon), max: TYPE_ICON_MAX_BYTES }),
        })
        return
      }
      if ('color' in changes && validateColorInput(changes.color)) {
        ctx.addIssue({
          code: 'custom',
          path: ['color'],
          message: t('types.invalid.color'),
        })
      }
    })
}

const entry = { id: z.string().min(1), enabled: z.boolean() }
const strings = z.array(z.string())
export const footprintMatchingConfigSchema = z.object({
  schema_version: z.number().int(), revision: z.number().int().nonnegative(),
  settings: z.object({
    min_score: z.number(), top_k_per_symbol: z.number().int().min(1).max(50),
    allow_ep_pad_delta: z.number().int(), use_ki_fp_filters: z.boolean(),
    weights: z.object({
      ki_fp_filter: z.number(), rule_match: z.number(), package_token: z.number(),
      pin_count_exact: z.number(), name_similarity: z.number(), same_component_library: z.number(),
    }),
  }),
  rules: z.array(z.object({
    ...entry, priority: z.number().int(), score_boost: z.number(),
    prefer_footprint_libs: strings, footprint_pattern: z.string(), exclude_pattern: z.string(),
    when: z.object({ component_types: strings, pin_count_min: z.number().int(),
      pin_count_max: z.number().int(), field: z.string(), pattern: z.string(), case_sensitive: z.boolean() }),
  })),
  package_aliases: z.array(z.object({
    ...entry, canonical: z.string(), patterns: strings, prefer_footprint_libs: strings, footprint_prefix: z.string(),
  })),
  exceptions: z.array(z.object({
    ...entry, field: z.string(), key: z.string(), pin_count: z.number().int(), target_footprint: z.string(),
  })),
})
