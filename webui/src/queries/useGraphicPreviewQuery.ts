import { useEffect, useState } from 'react'
import { useQuery } from '@tanstack/react-query'
import { queryClient } from '../lib/queryClient.ts'
import { loadGraphicPreview } from '../services/graphicPreview.ts'
import { queryKeys } from './queryKeys.ts'

export function useGraphicPreviewQuery(src: string | null | undefined) {
  const key = src || ''
  const query = useQuery({
    queryKey: queryKeys.graphicPreview(key),
    queryFn: ({ signal }) => loadGraphicPreview(key, signal),
    enabled: Boolean(key),
    retry: false,
    staleTime: 0,
    gcTime: 0,
  }, queryClient)

  const [entry, setEntry] = useState<{ blob: Blob; url: string } | null>(null)

  useEffect(() => {
    const blob = query.data
    if (!blob) {
      setEntry(null)
      return undefined
    }
    const url = URL.createObjectURL(blob)
    setEntry({ blob, url })
    return () => { URL.revokeObjectURL(url) }
  }, [query.data])

  const url = !query.isFetching && query.data && entry?.blob === query.data ? entry.url : ''
  const error = query.isError
    ? (query.error instanceof Error ? query.error.message : String(query.error ?? ''))
    : null

  return {
    url,
    loading: Boolean(key) && (query.isPending || query.isFetching),
    error,
    refetch: query.refetch,
  }
}
