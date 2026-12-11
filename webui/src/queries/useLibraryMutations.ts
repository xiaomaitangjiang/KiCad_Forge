import { useMutation } from '@tanstack/react-query'
import { api } from '../api.ts'
import { queryClient } from '../lib/queryClient.ts'
import type { TypeMutation } from '../models/api-requests.ts'
import { appPluginRuntime } from '../plugin-host/app-host.ts'
import { queryKeys } from './queryKeys.ts'

export function useDeleteLibraryMutation() {
  return useMutation({
    mutationFn: ({ id, deleteFile }: { id: string; deleteFile: boolean }) =>
      api.deleteLibrary(id, deleteFile),
    onSuccess: () => {
      void queryClient.invalidateQueries({ queryKey: queryKeys.libraries })
    },
  }, queryClient)
}

export function useDeleteSymbolMutation() {
  return useMutation({
    mutationFn: (symbolId: string) => api.deleteSymbol(symbolId),
  }, queryClient)
}

export function useTogglePluginMutation() {
  return useMutation({
    mutationFn: ({ id, enabled }: { id: string; enabled: boolean }) =>
      appPluginRuntime.loader.setEnabled(id, enabled),
    onSuccess: () => {
      void queryClient.invalidateQueries({ queryKey: queryKeys.plugins })
    },
  }, queryClient)
}

export function useSaveComponentTypeMutation() {
  return useMutation({
    mutationFn: (payload: TypeMutation) => api.saveComponentType(payload),
    onSuccess: () => {
      void queryClient.invalidateQueries({ queryKey: queryKeys.componentTypes })
    },
  }, queryClient)
}

export function useBindFootprintMutation() {
  return useMutation({
    mutationFn: ({ symbolId, footprintId }: { symbolId: string; footprintId: string }) =>
      api.bindFootprint(symbolId, footprintId),
  }, queryClient)
}
