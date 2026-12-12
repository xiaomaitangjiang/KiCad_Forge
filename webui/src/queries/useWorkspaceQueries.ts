import { useMemo } from 'react'
import { skipToken, useQuery, type QueryKey } from '@tanstack/react-query'
import { api } from '../api.ts'
import { queryClient } from '../lib/queryClient.ts'
import { buildTypeMap, type ComponentType } from '../lib/typeMetadata.ts'
import type { ComponentLibrary, InstalledPlugin, Issue, SymbolLibrary, WorkspaceSettings } from '../models/workspace.ts'
import { queryKeys } from './queryKeys.ts'

export type TrackedQueryOutcome<T> =
  | { status: 'published'; data: T }
  | { status: 'superseded' }
  | { status: 'failed'; error: unknown }

let nextGeneration = 0
const keyGenerations = new Map<string, number>()

function keyId(queryKey: QueryKey): string {
  return JSON.stringify(queryKey)
}

export function resetTrackedQueries(): void {
  keyGenerations.clear()
  void queryClient.cancelQueries()
  queryClient.clear()
}

export async function fetchTrackedQuery<T>(
  queryKey: QueryKey,
  queryFn: () => Promise<T>,
  validate?: (value: T) => boolean,
): Promise<TrackedQueryOutcome<T>> {
  const id = keyId(queryKey)
  const gen = ++nextGeneration
  keyGenerations.set(id, gen)
  // Cancel any stale in-flight request for this exact key so a newer read always hits the server.
  await queryClient.cancelQueries({ queryKey, exact: true })
  if (keyGenerations.get(id) !== gen) return { status: 'superseded' }
  try {
    const data = await queryClient.fetchQuery({
      queryKey,
      queryFn: async () => {
        const result = await queryFn()
        if (validate && !validate(result)) {
          throw new Error('Invalid response shape')
        }
        return result
      },
      staleTime: 0,
      retry: false,
    })
    if (keyGenerations.get(id) !== gen) return { status: 'superseded' }
    return { status: 'published', data }
  } catch (error) {
    if (keyGenerations.get(id) !== gen) return { status: 'superseded' }
    return { status: 'failed', error }
  }
}

export async function fetchWorkspaceConfig() {
  return fetchTrackedQuery<WorkspaceSettings>(queryKeys.settings, () => api.loadConfig())
}

export async function fetchWorkspaceCompLibraries() {
  return fetchTrackedQuery<ComponentLibrary[]>(queryKeys.compLibraries, () => api.compLibraries(), Array.isArray)
}

export async function fetchWorkspaceLibraries() {
  return fetchTrackedQuery<SymbolLibrary[]>(queryKeys.libraries, () => api.libraries(), Array.isArray)
}

export async function fetchWorkspacePlugins() {
  return fetchTrackedQuery<InstalledPlugin[]>(queryKeys.plugins, () => api.plugins(), Array.isArray)
}

export async function fetchWorkspaceIssues(
  activeLib: string,
  scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean },
) {
  const target = scope ?? (activeLib ? { component_library_id: activeLib } : {})
  return fetchTrackedQuery<Issue[]>(queryKeys.issues(activeLib), () => api.check(target), Array.isArray)
}


// Bootstrap owns the first read. Passive observers also see tracked refreshes without a second mount fetch.
const emptySettings: WorkspaceSettings = {}
export const readSettings = () => queryClient.getQueryData<WorkspaceSettings>(queryKeys.settings) ?? emptySettings
export function useSettingsQuery() {
  return useQuery<WorkspaceSettings>({ queryKey: queryKeys.settings, queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptySettings
}

const emptyCompLibraries: ComponentLibrary[] = []
export const readCompLibraries = () => queryClient.getQueryData<ComponentLibrary[]>(queryKeys.compLibraries) ?? emptyCompLibraries
export function useCompLibrariesQuery() {
  return useQuery<ComponentLibrary[]>({ queryKey: queryKeys.compLibraries, queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptyCompLibraries
}

const emptyLibraries: SymbolLibrary[] = []
export const readLibraries = () => queryClient.getQueryData<SymbolLibrary[]>(queryKeys.libraries) ?? emptyLibraries
export function useLibrariesQuery() {
  return useQuery<SymbolLibrary[]>({ queryKey: queryKeys.libraries, queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptyLibraries
}

const emptyPlugins: InstalledPlugin[] = []
export function usePluginsQuery() {
  return useQuery<InstalledPlugin[]>({ queryKey: queryKeys.plugins, queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptyPlugins
}

const emptyIssues: Issue[] = []
export function useIssuesQuery(activeLib: string) {
  return useQuery<Issue[]>({ queryKey: queryKeys.issues(activeLib), queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptyIssues
}

const emptyComponentTypes: ComponentType[] = []
export function useComponentTypesQuery() {
  return useQuery<ComponentType[]>({ queryKey: queryKeys.componentTypes, queryFn: skipToken, gcTime: Infinity }, queryClient).data ?? emptyComponentTypes
}

export function useTypeMap() {
  const types = useComponentTypesQuery()
  return useMemo(() => buildTypeMap(types), [types])
}
