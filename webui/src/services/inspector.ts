// Transport adapter used by the React-free Inspector model.
import { api } from '../api.ts'
import { bindingResponse, candidates, matches, writeReceipt } from '../models/binding-response.ts'

export interface FootprintSearchOptions {
  signal?: AbortSignal
  library?: string
  component_library_id?: string
  pad_count?: number
  pad_tolerance?: number
  available_only?: boolean
  limit?: number
}

export interface ModelSearchOptions {
  signal?: AbortSignal
  format?: string
  component_library_id?: string
  available_only?: boolean
  limit?: number
}

export const inspectorService = {
  getBinding: (symbolId: string, options?: { signal?: AbortSignal }) => api.getBinding(symbolId, options).then(bindingResponse),
  getMatches: (symbolId: string, options?: { signal?: AbortSignal }) => api.symbolMatches(symbolId, options).then(matches),
  searchFootprints: (query: string, near: string, options?: FootprintSearchOptions) =>
    api.searchFootprints(query, near, options).then(candidates),
  listFootprintLibraries: (componentLibraryId?: string, options?: { signal?: AbortSignal }) =>
    api.listFootprintLibraries(componentLibraryId, options).then(list => (Array.isArray(list) ? list : [])),
  searchModels: (query: string, near: string, options?: ModelSearchOptions) =>
    api.searchModels(query, near, options).then(candidates),
  bindFootprint: (symbolId: string, footprintId: string) => api.bindFootprint(symbolId, footprintId).then(writeReceipt),
  bindModel: (footprintId: string, modelId: string) => api.bindModel(footprintId, modelId).then(writeReceipt),
}
