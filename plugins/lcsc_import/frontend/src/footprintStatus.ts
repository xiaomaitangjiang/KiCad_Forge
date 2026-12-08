// The importer displays the server's footprint status for each reuse candidate.
interface CandidateStatus {
  footprint_status?: string
  footprint_reason?: string
}

const labels: Record<string, string> = {
  available: 'available',
  unassigned: 'unassigned',
  not_found: 'notFound',
  ambiguous: 'ambiguous',
  stale: 'stale',
  check_failed: 'checkFailed',
}

export function footprintIsAvailable(candidate?: CandidateStatus | null) {
  return candidate?.footprint_status === 'available'
}

export function footprintView(candidate?: CandidateStatus | null) {
  const raw = candidate?.footprint_status
  const status = raw && Object.hasOwn(labels, raw) ? raw : 'unknown'
  const reason = candidate?.footprint_reason
  return {
    status,
    labelKey: 'footprintStatus.' + (labels[status] ?? 'unknown'),
    reasonKey: reason ? 'footprintStatus.reason.' + reason : '',
  }
}
