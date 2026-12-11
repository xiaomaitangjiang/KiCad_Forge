import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { useMutation, useQuery, type QueryKey } from '@tanstack/react-query'
import { api } from '../api.ts'
import { queryClient } from '../lib/queryClient.ts'
import { buildTypeMap, parseTypeList, type ComponentType } from '../lib/typeMetadata.ts'
import type { ConfigPatch, TypeMutation } from '../models/api-requests.ts'
import type { ComponentLibrary, InstalledPlugin, Issue, SymbolLibrary, WorkspaceSettings } from '../models/workspace.ts'
import { queryKeys } from './queryKeys.ts'

export type TrackedQueryOutcome<T> =
  | { status: 'published'; data: T }
  | { status: 'superseded' }
  | { status: 'failed'; error: unknown }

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
  const gen = (keyGenerations.get(id) ?? 0) + 1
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
  return fetchTrackedQuery<ComponentLibrary[]>(queryKeys.compLibraries, () => api.compLibraries())
}

export async function fetchWorkspaceLibraries() {
  return fetchTrackedQuery<SymbolLibrary[]>(queryKeys.libraries, () => api.libraries(), Array.isArray)
}

export async function fetchWorkspacePlugins() {
  return fetchTrackedQuery<InstalledPlugin[]>(queryKeys.plugins, () => api.plugins())
}

export async function fetchWorkspaceIssues(
  activeLib: string,
  scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean },
) {
  const target = scope ?? (activeLib ? { component_library_id: activeLib } : {})
  return fetchTrackedQuery<Issue[]>(queryKeys.issues(activeLib), () => api.check(target), Array.isArray)
}

export function useSettingsQuery() {
  const query = useQuery({
    queryKey: queryKeys.settings,
    queryFn: () => api.loadConfig(),
  }, queryClient)

  const saveMutation = useMutation({
    mutationFn: (patch: ConfigPatch) => api.saveConfig(patch),
    onMutate: async (patch) => {
      await queryClient.cancelQueries({ queryKey: queryKeys.settings })
      const previous = queryClient.getQueryData<WorkspaceSettings>(queryKeys.settings)
      queryClient.setQueryData<WorkspaceSettings>(queryKeys.settings, (old) => ({ ...(old ?? {}), ...patch }))
      return { previous }
    },
    onError: (_error, _patch, context) => {
      if (context?.previous !== undefined) {
        queryClient.setQueryData(queryKeys.settings, context.previous)
      }
    },
  }, queryClient)

  return {
    settings: query.data ?? {},
    configReady: query.data !== undefined,
    loadSettings: () => query.refetch().then((r) => r.data ?? null),
    saveSettings: saveMutation.mutateAsync,
  }
}

export function useCompLibrariesQuery() {
  const query = useQuery({
    queryKey: queryKeys.compLibraries,
    queryFn: () => api.compLibraries(),
  }, queryClient)
  return {
    compLibraries: Array.isArray(query.data) ? query.data : [],
    compLibrariesReady: query.data !== undefined || Boolean(query.error),
    loadCompLibraries: () => query.refetch().then((r) => r.data ?? null),
  }
}

export function useLibrariesQuery() {
  const query = useQuery({
    queryKey: queryKeys.libraries,
    queryFn: () => api.libraries(),
  }, queryClient)
  return {
    libraries: Array.isArray(query.data) ? query.data : [],
    librariesError: query.error ?? null,
    loadLibraries: () => query.refetch().then((r) => (Array.isArray(r.data) ? r.data : null)),
  }
}

export function usePluginsQuery() {
  const query = useQuery({
    queryKey: queryKeys.plugins,
    queryFn: () => api.plugins(),
  }, queryClient)
  return {
    plugins: Array.isArray(query.data) ? query.data : [],
    loadPlugins: () => query.refetch().then((r) => (Array.isArray(r.data) ? r.data : null)),
  }
}

export function useIssuesQuery(activeLib: string) {
  const query = useQuery({
    queryKey: queryKeys.issues(activeLib),
    queryFn: () => api.check(activeLib ? { component_library_id: activeLib } : {}),
  }, queryClient)
  return {
    issues: Array.isArray(query.data) ? query.data : [],
    loadIssues: () => query.refetch().then((r) => (Array.isArray(r.data) ? r.data : null)),
  }
}

/// 元件类型表 TanStack Query Hook：保留严格代次/校验/写入冻结语义，
/// 并同步写入 queryClient 缓存。
export function useComponentTypesQuery() {
  const [types, setTypes] = useState<ComponentType[]>([])
  const [loading, setLoading] = useState(false)
  const [loaded, setLoaded] = useState(false)
  const [error, setError] = useState<string | null>(null)
  const [stale, setStale] = useState(false)

  const generation = useRef(0)
  const mutating = useRef(false)
  const alive = useRef(true)
  const loadedRef = useRef(false)
  const staleRef = useRef(false)
  const lastError = useRef<string | null>(null)

  const read = useCallback(async (gen: number) => {
    try {
      const data = await queryClient.fetchQuery({
        queryKey: [...queryKeys.componentTypes, gen],
        queryFn: () => api.compTypes(),
        staleTime: 0,
        gcTime: 0,
        retry: false,
      })
      if (!alive.current || gen !== generation.current) return { status: 'superseded' }
      const parsed = parseTypeList(data)
      if (!parsed.ok) throw new Error(parsed.error)
      queryClient.setQueryData(queryKeys.componentTypes, parsed.list)
      setTypes(parsed.list)
      setError(null)
      lastError.current = null
      setLoaded(true)
      loadedRef.current = true
      setStale(false)
      staleRef.current = false
      return { status: 'published', types: parsed.list }
    } catch (cause) {
      if (!alive.current || gen !== generation.current) return { status: 'superseded' }
      const message = cause instanceof Error ? cause.message : String(cause)
      setError(message)
      lastError.current = message
      return { status: 'failed', error: message }
    } finally {
      if (alive.current && gen === generation.current) setLoading(false)
    }
  }, [])

  const startRead = useCallback(() => {
    const gen = ++generation.current
    setLoading(true)
    return gen
  }, [])

  const reload = useCallback(() => read(startRead()), [read, startRead])

  const mutate = useCallback(async (payload: TypeMutation) => {
    if (mutating.current) return { ok: false, busy: true }
    if (staleRef.current || !loadedRef.current) {
      return { ok: false, blocked: true, error: lastError.current || '' }
    }
    mutating.current = true
    generation.current += 1
    setLoading(false)
    try {
      let response
      try {
        response = await api.saveComponentType(payload)
      } catch (cause) {
        return { ok: false, error: cause instanceof Error ? cause.message : String(cause) }
      }
      if (!alive.current) return { ok: false, error: '' }
      if (!response?.ok) {
        return {
          ok: false,
          error: response?.error || '',
          references: response?.references || 0,
        }
      }
      const id = response.id || ('id' in payload ? payload.id : '')
      staleRef.current = true
      setStale(true)
      const fresh = await read(startRead())
      if (fresh.status === 'published') return { ok: true, id }
      if (fresh.status === 'superseded') {
        return { ok: true, id, refreshError: staleRef.current ? (lastError.current || '') : '' }
      }
      return { ok: true, id, refreshError: fresh.error || lastError.current || '' }
    } finally {
      mutating.current = false
    }
  }, [read, startRead])

  useEffect(() => {
    alive.current = true
    void reload()
    return () => {
      alive.current = false
      generation.current += 1
    }
  }, [reload])

  const typeMap = useMemo(() => buildTypeMap(types), [types])

  return {
    types,
    typeMap,
    loading,
    loaded,
    error,
    stale,
    canWrite: loaded && !stale,
    reload,
    mutate,
  }
}
