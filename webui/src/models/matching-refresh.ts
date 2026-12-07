import { asApiError } from '../api.ts'
import { readDataVersion, statusConfirmsReceipt, type DataVersion } from '../lib/desktopSession.ts'
import { committedRefreshOutcome, type MatchingReport } from '../lib/typeMatching.ts'
import type { RefreshResult } from './workspace.ts'

interface Outcome { status: string; reason?: string | null; error?: unknown; version?: unknown }
interface Services {
  queryKey(): string
  status(): { known?: boolean; stale?: boolean; version?: DataVersion | null }
  symbols(): Promise<Outcome>
  libraries(): Promise<Outcome>
  readStatus(): Promise<Outcome>
  begin(): boolean
  end(): void
}
interface Watch { pause(): void; resume(version?: DataVersion | null): void }

export function createMatchingRefresh(services: Services) {
  let latest: {key: string; report: MatchingReport | null; confirmed?: DataVersion | null} | null = null
  let writing = false
  let watch: Watch | null = null
  async function refreshMatchingViews(report: MatchingReport | null, previous: RefreshResult | null, restart = false): Promise<RefreshResult> {
    const key = services.queryKey()
    const discarded = { status: 'superseded', discarded: true, details: [] }
    if (previous && (latest?.key !== key
      || latest.report !== report)) return discarded
    const run: NonNullable<typeof latest> = { key, report }
    latest = run
    const current = () => latest === run && services.queryKey() === key
    const receipt = readDataVersion(report)
    const knownHostAtStart = services.status().version?.instance_id
    const jobs: Record<string, () => Promise<{status: string; reason?: string | null; error?: unknown}>> = {
      symbols: services.symbols,
      libraries: services.libraries,
      status: async () => {
        if (statusConfirmsReceipt(services.status(), receipt)) return { status: 'published' }
        const result = await services.readStatus()
        if (result.status !== 'published' || !receipt) return result
        const version = 'version' in result ? readDataVersion(result.version) : null
        if (version?.instance_id === receipt.instance_id && version.data_revision >= receipt.data_revision)
          return result
        if (version?.instance_id && version.instance_id !== receipt.instance_id) {
          // With no previous refresh, both sources were read after this host was observed.
          if ((!previous || restart) && knownHostAtStart === version.instance_id) return result
          const symbols = await services.symbols()
          if (symbols.status !== 'published') return symbols
          return services.libraries()
        }
        return { status: 'failed', reason: 'busy' }
      },
    }
    const pending = !restart && previous?.details
      ? previous.details.filter(item => item.status !== 'published').map(item => item.source.split('.').at(-1))
      : Object.keys(jobs)
    const results: PromiseSettledResult<unknown>[] = []
    const sources = []
    for (const name of pending) {
      if (!current()) return discarded
      if (!name || !jobs[name]) continue
      sources.push(`classifying.sources.${name}`)
      try {
        let outcome = await jobs[name]()
        for (const delay of [80, 180]) {
          if (outcome?.reason !== 'busy' && asApiError(outcome?.error).status !== 503) break
          await new Promise(resolve => setTimeout(resolve, delay))
          if (!current()) return discarded
          outcome = await jobs[name]()
        }
        results.push({ status: 'fulfilled', value: outcome })
      } catch (reason) { results.push({ status: 'rejected', reason }) }
    }
    if (!current()) return discarded
    const result = committedRefreshOutcome(results, sources)
    if (result.status === 'published') run.confirmed = receipt
    return result
  }
  return {
    refreshMatchingViews,
    canRead: () => !writing,
    attachWatch(next: Watch) {
      watch = next
      if (writing) watch.pause()
      return () => { if (watch === next) watch = null }
    },
    beginMatchingWrite() {
      if (!services.begin()) return false
      writing = true
      latest = null
      watch?.pause()
      return true
    },
    endMatchingWrite() {
      writing = false
      services.end()
      watch?.resume(latest?.confirmed)
    },
  }
}
