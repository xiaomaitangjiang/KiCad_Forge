import type {CommandsContract, FootprintsContract, GraphicsContract, LibrariesContract, PluginContext, SymbolsContract, SymbolSnapshot, WorkspaceSnapshot} from '@kiforge/plugin-sdk'
type Fields = Record<string, string>
type Row = Record<string, unknown>
export type Refresh = Partial<Record<'symbols' | 'libraries' | 'status' | 'componentLibraries', () => unknown>>
type Options = {getRefresh?: () => Refresh; api?: typeof hostApi; overlays?: PluginContext['overlays']}
// Host-side query contracts and refresh commands. Task/import contracts have
// separate clients because they carry plugin-bound identities and lifecycles.
import { api as hostApi, asApiError } from '../api.ts'
import { createSnapshotStore } from './model.ts'

// Fixed, shallow HTTP-to-SDK mappings. Raw API consumers keep their existing DTOs.
const SYMBOL_FIELDS = {
  id: 'id', name: 'name', library_id: 'libraryId', library_name: 'libraryName',
  type_id: 'typeId', type: 'typeName', mpn: 'mpn', value: 'value', footprint: 'footprint',
  pins: 'pins', locked: 'locked',
}
const SYMBOL_LIBRARY_FIELDS = {
  id: 'id', name: 'name', file_path: 'path', path: 'path', symbol_count: 'symbolCount', locked: 'locked',
}
const COMPONENT_LIBRARY_FIELDS = {
  id: 'id', name: 'name', symbol_path: 'symbolPath', footprint_path: 'footprintPath',
  enabled: 'enabled', locked: 'locked', is_protected: 'isProtected',
}
const BINDING_FIELDS = {
  footprint_id: 'footprintId', footprint_name: 'footprintName', footprint_status: 'footprintStatus',
  model_id: 'modelId', model_name: 'modelName',
}
const MATCH_FIELDS = {
  footprint_id: 'footprintId', footprint: 'name', library: 'library', score: 'score',
  footprint_status: 'footprintStatus', footprint_reason: 'reason',
}
const FOOTPRINT_FIELDS = {
  id: 'footprintId', name: 'name', library: 'library', score: 'score', pad_count: 'padCount',
  footprint_status: 'footprintStatus', footprint_reason: 'reason',
}
const GRAPHIC_SOURCE = {
  mode: 'mode', content: 'content', symbolName: 'symbol_name', symbolId: 'symbol_id',
  footprintId: 'footprint_id', name: 'name', libraryId: 'library_id',
  libraryName: 'library_name', library: 'library', componentLibraryId: 'component_library_id',
}
const GRAPHIC_FIELDS = {
  svg: 'svg', bbox: 'bbox', view_box: 'viewBox', union_bbox: 'unionBbox',
  before_svg: 'beforeSvg', after_svg: 'afterSvg', overlay_svg: 'overlaySvg',
  change_kind: 'changeKind', warnings: 'warnings', units: 'units', body_styles: 'bodyStyles',
  active_unit: 'activeUnit', active_body_style: 'activeBodyStyle',
  changed_units: 'changedUnits', primitive_count: 'primitiveCount',
  layers: 'layers', pad_count: 'padCount',
}
const GRAPHIC_IDENTITY = {
  mode: 'mode', id: 'id', name: 'name', library: 'library',
  library_id: 'libraryId', component_library_id: 'componentLibraryId',
}
const GRAPHIC_SUMMARY = {
  graphics_changed: 'graphicsChanged', pins_changed: 'pinsChanged', pads_changed: 'padsChanged',
  properties_changed: 'propertiesChanged', shapes_changed: 'shapesChanged', texts_changed: 'textsChanged',
  properties: 'properties', metadata: 'metadata',
}
const COMMAND_REFRESHES = {
  refreshSymbols: ['symbols'],
  refreshLibraries: ['libraries'],
  refreshStatus: ['status'],
  refreshAll: ['symbols', 'libraries', 'status'],
} as const

function assertSuccess(input: unknown) {
  const value = input as Row | null
  if (value?.ok === false) {
    const error = new Error(String(value.error || 'Host operation failed'))
    Object.assign(error, {kind: 'business', code: value.error_code ?? value.code, payload: value})
    throw error
  }
  return value
}

function invalidResponse() {
  const error = new TypeError('Invalid host API response')
  Object.assign(error, {kind: 'parse'})
  return error
}

function record(value: unknown): Row {
  assertSuccess(value)
  if (value === null || typeof value !== 'object' || Array.isArray(value)) throw invalidResponse()
  return value as Row
}

function mapDto<T = Row>(input: unknown, fields: Fields): T {
  const value = record(input)
  const dto: Row = {}
  for (const source in fields) {
    if (value[source] !== undefined) dto[fields[source]] = value[source]
  }
  return dto as T
}

function mapRows<T = Row>(value: unknown, fields?: Fields): T[] {
  assertSuccess(value)
  if (!Array.isArray(value)) throw invalidResponse()
  if (fields) return value.map((row) => mapDto<T>(row, fields))
  value.forEach(record)
  return value
}

function assertWriteSuccess(value: unknown) {
  if (record(value).ok !== true) throw invalidResponse()
}

async function readOptional<T>(read: () => Promise<unknown>, map: (value: unknown) => T) {
  try {
    return map(await read())
  } catch (error) {
    if (asApiError(error).kind === 'http' && asApiError(error).status === 404) return null
    throw error
  }
}

function createGraphics(api: typeof hostApi): GraphicsContract {
  async function render<T>(path: string, input: {source?: unknown; before?: unknown; after?: unknown}, signal?: AbortSignal): Promise<T> {
    const diff = path.startsWith('diff/')
    const source = (spec: unknown) => spec === null ? null : mapDto(spec, GRAPHIC_SOURCE)
    const options = mapDto(input, {
      unit: 'unit', bodyStyle: 'body_style', showPadNumbers: 'show_pad_numbers',
    })
    const body = diff ? { before: source(input.before), after: source(input.after), options }
      : { source: source(input.source), options }
    let value
    try {
      value = record(await api.graphics(path, body, signal))
    } catch (cause) {
      const error = asApiError(cause)
      if (typeof error.payload?.code === 'string') error.code = error.payload.code
      if (Array.isArray(error.payload?.candidates))
        Object.assign(error, {candidates: mapRows(error.payload.candidates, GRAPHIC_IDENTITY)})
      throw error
    }
    const dto = mapDto(value, GRAPHIC_FIELDS)
    if (value.ok !== true || !Array.isArray(dto.viewBox) || dto.viewBox.length !== 4 ||
        !dto.viewBox.every(Number.isFinite) || dto.viewBox[2] <= 0 || dto.viewBox[3] <= 0 ||
        !Array.isArray(dto.warnings)) throw invalidResponse()
    if (!diff) {
      if (typeof dto.svg !== 'string') throw invalidResponse()
      return { ...dto, resolved: mapDto(value.resolved, GRAPHIC_IDENTITY) } as T
    }
    if (typeof dto.overlaySvg !== 'string' ||
        [dto.beforeSvg, dto.afterSvg].some(svg => svg !== null && typeof svg !== 'string') ||
        !['added', 'removed', 'modified', 'unchanged'].includes(String(dto.changeKind))) throw invalidResponse()
    const changedViews = value.changed_views === undefined ? {}
      : { changedViews: mapRows(value.changed_views, { unit: 'unit', body_style: 'bodyStyle' }) }
    const identity = (item: unknown) => item === null ? null : mapDto(item, GRAPHIC_IDENTITY)
    return { ...dto, ...changedViews, summary: mapDto(value.summary, GRAPHIC_SUMMARY),
      resolvedBefore: identity(value.resolved_before), resolvedAfter: identity(value.resolved_after) } as T
  }
  return {
    renderSymbol: (input, signal) => render('symbol', input, signal),
    renderFootprint: (input, signal) => render('footprint', input, signal),
    diffSymbol: (input, signal) => render('diff/symbol', input, signal),
    diffFootprint: (input, signal) => render('diff/footprint', input, signal),
  }
}

export function createHostServices({ getRefresh = () => ({}), api = hostApi, overlays }: Options = {}) {
  const workspaceStore = createSnapshotStore<WorkspaceSnapshot>(
    { workspaceId: null, selectedSymbolId: null, libraryFilterId: null },
    { freeze: true },
  )

  function setScope(scope: Partial<WorkspaceSnapshot>) {
    const current = workspaceStore.getSnapshot()
    workspaceStore.set({
      workspaceId: scope?.workspaceId ?? null,
      selectedSymbolId: scope?.selectedSymbolId ?? null,
      libraryFilterId: scope?.libraryFilterId ?? null,
    })
    return current
  }

  const symbols: SymbolsContract = {
    async list(query = {}) {
      return mapRows(await api.symbols(query.q ?? '', query.libraryId ?? ''), SYMBOL_FIELDS)
    },
    get: (id) => readOptional(() => api.symbol(id), (value) => mapDto<SymbolSnapshot>(value, SYMBOL_FIELDS)),
    binding: (symbolId) => readOptional(() => api.getBinding(symbolId), (value) => ({
      symbolId, ...mapDto<Row>(value, BINDING_FIELDS),
    })),
    async bindFootprint(symbolId, footprintId) {
      assertWriteSuccess(await api.bindFootprint(symbolId, footprintId))
    },
    async bindModel(footprintId, modelId) {
      assertWriteSuccess(await api.bindModel(footprintId, modelId))
    },
    async matches(symbolId) {
      return mapRows(await api.symbolMatches(symbolId), MATCH_FIELDS)
    },
  }

  const libraries: LibrariesContract = {
    async symbolLibraries() {
      return mapRows(await api.libraries(), SYMBOL_LIBRARY_FIELDS)
    },
    async componentLibraries() {
      return mapRows(await api.compLibraries(), COMPONENT_LIBRARY_FIELDS)
    },
    async componentSymbolLibraries(componentLibraryId) {
      const value = record(await api.componentSymbolLibraries(componentLibraryId))
      if (typeof value.can_create !== 'boolean' ||
          (value.case_sensitive !== undefined && typeof value.case_sensitive !== 'boolean')) {
        throw invalidResponse()
      }
      return {
        libraries: mapRows(value.libraries, SYMBOL_LIBRARY_FIELDS),
        canCreate: value.can_create === true,
        ...(value.case_sensitive === undefined ? {} : { caseSensitive: value.case_sensitive }),
      }
    },
    async registerComponentLibrary(input) {
      const response = record(await api.saveCompLibrary({
        action: 'add',
        name: input.name,
        symbol_path: input.symbolPath,
        footprint_path: input.footprintPath || input.symbolPath,
        model_3d_path: input.model3dPath || '',
        enabled: true,
      }))
      const created = record(response.library)
      if (typeof created.id !== 'string' || !created.id) throw invalidResponse()
      if (input.importNow) {
        assertSuccess(await api.saveCompLibrary({ action: 'import' }))
      }
      await getRefresh()?.componentLibraries?.()
      return {
        id: created.id,
        name: typeof created.name === 'string' ? created.name : input.name,
        symbolPath: input.symbolPath,
        footprintPath: input.footprintPath || input.symbolPath,
        enabled: true,
        locked: false,
        isProtected: false,
      }
    },
  }

  const footprints: FootprintsContract = {
    async search(q, near) {
      return mapRows(await api.searchFootprints(q, near), FOOTPRINT_FIELDS)
    },
    async searchModels(q, near) {
      return mapRows(await api.searchModels(q, near))
    },
  }

  const commands: CommandsContract = {
    async run(command) {
      if (!Object.hasOwn(COMMAND_REFRESHES, command)) throw new Error(`Unknown command: ${String(command)}`)
      const sources = COMMAND_REFRESHES[command]
      const refresh = getRefresh() ?? {}
      for (const source of sources) {
        if (typeof refresh[source] !== 'function') throw new Error(`Refresh ${source} is not available`)
      }
      for (const source of sources) await refresh[source]!()
    },
    async openUrl(url) {
      assertWriteSuccess(await api.openUrl(url))
    },
    async pickFolder() {
      const result = await api.pickFolder() as unknown
      if (result === null || typeof result !== 'object' || Array.isArray(result)) throw invalidResponse()
      const row = result as Row
      if (row.ok === false) {
        if (typeof row.error === 'string' && row.error) assertSuccess(row)
        return null
      }
      return typeof row.path === 'string' && row.path ? row.path : null
    },
    async importComponentLibrary() {
      assertSuccess(await api.saveCompLibrary({ action: 'import' }))
    },
  }

  return {
    workspace: {
      getSnapshot: workspaceStore.getSnapshot,
      subscribe: workspaceStore.subscribe,
      setScope,
    },
    symbols,
    libraries,
    footprints,
    commands,
    ...(typeof api.graphics === 'function' ? { graphics: createGraphics(api) } : {}),
    ...(overlays ? { overlays } : {}),
  }
}
