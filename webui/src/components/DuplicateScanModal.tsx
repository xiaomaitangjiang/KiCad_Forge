import { asApiError } from '../api.ts'
import type { DuplicateGroup, DuplicateMember, DuplicateReport, ComponentLibrary, SymbolLibrary } from '../models/workspace.ts'
interface Props {
  onClose(): void
  onLocate(member: DuplicateMember, signal: AbortSignal): Promise<void>
  packages: ComponentLibrary[]
  libraries: SymbolLibrary[]
  activePackageId: string
  status?: {version?: {instance_id: string; data_revision: number} | null}
}
import { useEffect, useReducer, useRef, useState } from 'react'
import { useTranslation } from 'react-i18next'
import { api } from '../api.ts'
import { Modal } from './Modals.ts'
import SymbolScopeSelect from './SymbolScopeSelect.tsx'
import { useSymbolScope } from '../hooks/useSymbolScope.ts'

function Pagination({ offset, size, count, disabled, onPage }: {offset: number; size: number; count: number; disabled: boolean; onPage(offset: number): void}) {
  const { t } = useTranslation()
  if (count <= size) return null
  return <div className="matching-rule-pages">
    <button className="btn-ghost" disabled={disabled || offset === 0}
      onClick={() => onPage(offset - size)}>{t('matching.previousPage')}</button>
    <span>{t('matching.page', { page: Math.floor(offset / size) + 1, total: Math.ceil(count / size) })}</span>
    <button className="btn-ghost" disabled={disabled || offset + size >= count}
      onClick={() => onPage(offset + size)}>{t('matching.nextPage')}</button>
  </div>
}

export default function DuplicateScanModal({ onClose, onLocate, packages, libraries, activePackageId, status }: Props) {
  const { t } = useTranslation()
  const selector = useSymbolScope(packages, libraries, activePackageId, t)
  const { scope } = selector
  const [report, setReport] = useState<(DuplicateReport & {scopeKey: string; scopeLabel: string}) | null>(null)
  const initial = { busy: false, error: '', expired: false }
  const [{ busy, error, expired }, patch] = useReducer(
    (state: typeof initial, next: Partial<typeof initial>) => ({ ...state, ...next }), initial,
  )
  const request = useRef<AbortController | null>(null)
  const currentScope = useRef(scope?.key)
  currentScope.current = scope?.key
  useEffect(() => () => request.current?.abort(), [])

  const changed = status?.version && report && (status.version.instance_id !== report.instance_id
    || status.version.data_revision > report.data_revision)
  const stale = Boolean(changed || expired)

  function cancel() {
    request.current?.abort()
    request.current = null
    patch({ busy: false })
  }

  async function read<T>(run: (signal: AbortSignal) => Promise<T>, publish: (value: T, signal: AbortSignal) => void | Promise<void>) {
    if (request.current) return
    const controller = new AbortController()
    const key = currentScope.current
    request.current = controller
    patch({ error: '', busy: true })
    const active = () => !controller.signal.aborted && currentScope.current === key
    try {
      const response = await run(controller.signal)
      if (active()) await publish(response, controller.signal)
    } catch (failure) {
      const cause = asApiError(failure)
      if (!active()) return
      if (cause.status === 409) patch({ expired: true })
      patch({ error: cause.message })
    } finally {
      if (request.current === controller) {
        request.current = null
        patch({ busy: false })
      }
    }
  }

  function scan() {
    if (!scope || request.current) return
    setReport(null)
    patch({ expired: false })
    void read(signal => api.scanDuplicates(scope.params, signal), response => {
      setReport({ ...response, scopeKey: scope.key, scopeLabel: scope.label })
    })
  }

  function page(offset: number) {
    if (!report) return
    void read(signal => api.duplicateScanPage({ scan_id: report.scan_id, offset }, signal), response => {
      setReport({ ...response, scopeKey: report.scopeKey, scopeLabel: report.scopeLabel })
    })
  }

  function memberPage(group: DuplicateGroup, offset: number) {
    if (!report) return
    void read(signal => api.duplicateScanPage({ scan_id: report.scan_id, group: group.index, offset }, signal),
      response => setReport(previous => previous && ({
        ...previous, groups: previous.groups.map(item => item.index === group.index ? response.group : item),
      })))
  }

  function locate(group: DuplicateGroup, member: DuplicateMember) {
    if (!report) return
    void read(signal => api.duplicateScanPage({
      scan_id: report.scan_id, group: group.index, offset: group.member_offset,
    }, signal), async (response, signal) => {
      if (!response.group.members.some(item => item.id === member.id)) throw new Error(t('duplicates.locateFailed'))
      await onLocate(member, signal)
      if (!signal.aborted) onClose()
    })
  }

  const visible = report?.scopeKey === scope?.key ? report : null
  return <Modal title={t('duplicates.title')} onClose={onClose} className="duplicate-scan-modal">
    <SymbolScopeSelect model={selector} onChange={value => {
      cancel()
      selector.setSelection(value)
      setReport(null)
      patch({ error: '', expired: false })
    }} />
    <div className="matching-actions">
      <button className="btn-primary" disabled={!scope || busy} onClick={scan}>
        {t(visible ? 'duplicates.rescan' : 'duplicates.scan')}
      </button>
      {busy && <button className="btn-ghost" onClick={cancel}>{t('duplicates.cancel')}</button>}
    </div>
    {busy && <p role="status">{t('duplicates.reading')}</p>}
    {error && <p className="matching-alert" role="alert">{error}</p>}
    {stale && <p className="matching-alert" role="status">{t('duplicates.stale')}</p>}
    {visible && <>
      <p className="matching-hint">{t('matching.reportScope', { scope: visible.scopeLabel })}</p>
      <p className="matching-hint">{t('duplicates.summary', {
        symbols: visible.symbols, groups: visible.group_count, unchecked: visible.unchecked_count,
      })}</p>
      {visible.groups.map(group => <details className="matching-entry" key={group.index}>
        <summary>{t(`duplicates.evidence.${group.evidence}`)} · {group.key} ({group.member_count})</summary>
        {group.differences.length > 0 && <p className="matching-hint">
          {group.differences.map(key => t(`duplicates.differences.${key}`)).join(' · ')}
        </p>}
        <ul className="duplicate-members">
          {group.members.map(member => <li key={member.id}>
            <span className="duplicate-member-info">
              <strong>{member.name}</strong>
              <span>{[member.component_library_name, member.library_name].filter(Boolean).join(' / ')}</span>
              <span>{[member.lcsc_id, member.manufacturer, member.mpn, member.footprint,
                t('duplicates.pinCount', { count: member.pin_count })].filter(Boolean).join(' · ')}</span>
              {Array.isArray(member.pins) && member.pins.length > 0 && <details>
                <summary>{t('duplicates.pinDetails')}</summary>
                <ul>{member.pins.map((pin, index) => <li key={index}>
                  {[pin.number, pin.name, pin.electrical_type,
                    pin.x != null && pin.y != null ? `(${pin.x}, ${pin.y})` : null].filter(Boolean).join(' · ')}
                </li>)}</ul>
                {member.remaining_pins > 0 && <span>{t('duplicates.otherPins', { count: member.remaining_pins })}</span>}
              </details>}
            </span>
            <button className="btn-ghost" disabled={busy || stale}
              onClick={() => locate(group, member)}>{t('duplicates.locate')}</button>
          </li>)}
        </ul>
        <Pagination offset={group.member_offset} size={group.member_page_size} count={group.member_count}
          disabled={busy || stale} onPage={offset => memberPage(group, offset)} />
      </details>)}
      <Pagination offset={visible.offset} size={visible.page_size} count={visible.group_count}
        disabled={busy || stale} onPage={page} />
    </>}
  </Modal>
}
