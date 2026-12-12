import { api } from '../api.ts'
import type { TypeMutation } from '../models/api-requests.ts'
import { parseTypeList } from '../lib/typeMetadata.ts'
import { queryClient } from '../lib/queryClient.ts'
import { queryKeys } from '../queries/queryKeys.ts'

interface TypeReadState {
  compTypesLoaded: boolean
  compTypesLoading: boolean
  compTypesStale: boolean
  compTypesError: string | null
}

export function createComponentTypes(get: () => TypeReadState, set: (patch: Partial<TypeReadState>) => void) {
  let session = 0
  let compTypesGen = 0
  let compTypesMutating = false
  let compTypesAlive = false
  let compTypesLastError: string | null = null
  async function readCompTypes(gen: number) {
    try {
      const data = await queryClient.fetchQuery({
        queryKey: [...queryKeys.componentTypes, gen],
        queryFn: () => api.compTypes(),
        staleTime: 0,
        gcTime: 0,
        retry: false,
      })
      if (!compTypesAlive || gen !== compTypesGen) return { status: 'superseded' }
      const parsed = parseTypeList(data)
      if (!parsed.ok) throw new Error(parsed.error)
      queryClient.setQueryData(queryKeys.componentTypes, parsed.list)
      compTypesLastError = null
      set({
        compTypesError: null,
        compTypesLoaded: true,
        compTypesStale: false,
      })
      return { status: 'published', types: parsed.list }
    } catch (cause) {
      if (!compTypesAlive || gen !== compTypesGen) return { status: 'superseded' }
      const message = cause instanceof Error ? cause.message : String(cause)
      compTypesLastError = message
      set({ compTypesError: message })
      return { status: 'failed', error: message }
    } finally {
      if (compTypesAlive && gen === compTypesGen) set({ compTypesLoading: false })
    }
  }

  function startCompTypesRead() {
    const gen = ++compTypesGen
    set({ compTypesLoading: true })
    return gen
  }

  return {
    activate() { compTypesAlive = true },
    dispose() {
      session++
      compTypesAlive = false
      compTypesGen += 1
      compTypesMutating = false
      compTypesLastError = null
    },
    reloadCompTypes() {
      return readCompTypes(startCompTypesRead())
    },

    async mutateCompType(payload: TypeMutation) {
      if (compTypesMutating) return { ok: false, busy: true }
      const state = get()
      if (state.compTypesStale || state.compTypesError || !state.compTypesLoaded) {
        return { ok: false, blocked: true, error: compTypesLastError || '' }
      }
      const owner = session
      compTypesMutating = true
      compTypesGen += 1
      set({ compTypesLoading: false })
      try {
        let response
        try {
          response = await api.saveComponentType(payload)
        } catch (cause) {
          return { ok: false, error: cause instanceof Error ? cause.message : String(cause) }
        }
        if (!compTypesAlive || owner !== session) return { ok: false, error: '' }
        if (!response?.ok) {
          return {
            ok: false,
            error: response?.error || '',
            references: response?.references || 0,
          }
        }
        const id = response.id || ('id' in payload ? payload.id : '')
        set({ compTypesStale: true })
        const fresh = await readCompTypes(startCompTypesRead())
        if (fresh.status === 'published') return { ok: true, id }
        if (fresh.status === 'superseded') {
          return { ok: true, id, refreshError: get().compTypesStale ? (compTypesLastError || '') : '' }
        }
        return { ok: true, id, refreshError: fresh.error || compTypesLastError || '' }
      } finally {
        if (owner === session) compTypesMutating = false
      }
    },
  }
}
