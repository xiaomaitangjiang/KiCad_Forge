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
