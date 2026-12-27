import type {ModelApi, SymbolLibraryChoice, TaskHandle, TaskSnapshot} from '@kiforge/plugin-sdk'
import type {LcscTaskApi} from './task-adapter.ts'
import type {Candidate, Catalog, Choice, Device, Library, ProviderResult, Target} from './import-types.ts'
import {errorMessage, uncertainFailure} from './import-types.ts'
import {
  normalizeLcscId, createRequestGuard, pluginOutcome, parseAnalyzeResult,
  validateTargetLibrary, targetSnapshot,
  candidateIdentity, candidateSelectable, candidateChoice, sanitizeCandidates,
  buildImportBody, newOperationId, refreshOutcome,
  parseSymbolLibraries, validateSymbolLibraryChoice,
} from './lcscImport.ts'
import { createSnapshotStore } from '@kiforge/plugin-sdk'

export interface ModelOptions {
  api: LcscTaskApi; createStore?: ModelApi['createStore']
  pluginAction: {plugin: {id: string}; action: {name: string; analyze_action?: string}}
  compLibraries?: Library[]; loadCompLibraries?(): Promise<Library[] | null>
  onRefresh?(): Promise<void> | void; refreshSymbols?(): Promise<unknown>; loadLibraries?(): Promise<unknown>; loadStatus?(): Promise<unknown>
  toastMsg?(text: string): void; onClose?(): void; onTask?(handle: TaskHandle): void
  t?(key: string, options?: Record<string, unknown>): string
}
interface Intent {
  step: 'lookup' | 'target' | 'symbol' | 'footprint'; partNumber: string; inputError: string
  looking: boolean; lookupError: string; device: Device | null; targetId: string; target: Target | null
  symbolCatalog: Catalog | null; symbolLoading: boolean; symbolError: string; symbolChoice: SymbolLibraryChoice | null
  newSymbolName: string; choice: Choice | null; choiceFrom: string; manualQuery: string; manualResults: Candidate[] | null
  manualLoading: boolean; manualError: string; manualDropped: number; importError: string
  resultUnknown: boolean; canRetryIntent: boolean; busy: boolean; completed: boolean; refreshing: boolean
  refreshError: string; refreshSucceeded: boolean; frozen: boolean
}
type State = Intent & {compLibraries: Library[]; task: TaskSnapshot | null; toast: string; pluginAction: ModelOptions['pluginAction']}
export type LcscModel = ReturnType<typeof createLcscModel>
export type LcscModelSnapshot = ReturnType<LcscModel['getSnapshot']>

// The only business-state owner for both the inline plugin and standalone view.
// Existing parsing, target validation, operation identity and task transport are
// reused; no React state, independent polling or result cache lives here.
export function createLcscModel(initialOptions: ModelOptions) {
  let options = { ...initialOptions }
  let configuredCompLibraries = initialOptions.compLibraries
  const initial: Intent = {
    step: 'lookup',
    partNumber: '',
    inputError: '',
    looking: false,
    lookupError: '',
    device: null,
    targetId: '',
    target: null,
    symbolCatalog: null,
    symbolLoading: false,
    symbolError: '',
    symbolChoice: null,
    newSymbolName: '',
    choice: null,
    choiceFrom: '',
    manualQuery: '',
    manualResults: null,
    manualLoading: false,
    manualError: '',
    manualDropped: 0,
    importError: '',
    resultUnknown: false,
    canRetryIntent: false,
    busy: false,
    completed: false,
    refreshing: false,
    refreshError: '',
    refreshSucceeded: false,
    frozen: false,
  }
  const store = (options.createStore || createSnapshotStore)<State>({ ...initial,
    compLibraries: options.compLibraries || [], task: null, toast: '', pluginAction: options.pluginAction })
  let disposed = false, active = true, viewEpoch = 0, started = false
  let intentOperationId: string | null = null
  let pendingLookup: {token: ReturnType<typeof lookupGuard.begin>; value: string} | null = null
  let taskHandle: TaskHandle | null = null
  let taskOff: (() => void) | null = null
  const lookupGuard = createRequestGuard(), manualGuard = createRequestGuard(), symbolGuard = createRequestGuard()
  const t = (...args: Parameters<NonNullable<ModelOptions['t']>>) => options.t ? options.t(...args) : args[0]
  const patch = (values: Partial<State>) => { if (!disposed) store.update(previous =>
    Object.entries(values).every(([key, value]) => Object.is(previous[key as keyof State], value))
      ? previous : { ...previous, ...values }) }
  function setter<K extends keyof Intent>(key: K) {
    return (value: Intent[K]) => patch({ [key]: value } as Pick<Intent, K>)
  }
  const setStep = setter('step')
  const setPartNumber = setter('partNumber')
  const setInputError = setter('inputError')
  const setLooking = setter('looking')
  const setLookupError = setter('lookupError')
  const setDevice = setter('device')
  const setTargetId = setter('targetId')
  const setTarget = setter('target')
  const setSymbolCatalog = setter('symbolCatalog')
  const setSymbolLoading = setter('symbolLoading')
  const setSymbolError = setter('symbolError')
  const setSymbolChoice = setter('symbolChoice')
  const setNewSymbolName = setter('newSymbolName')
  const setChoice = setter('choice')
  const setChoiceFrom = setter('choiceFrom')
  const setManualQuery = setter('manualQuery')
  const setManualResults = setter('manualResults')
  const setManualLoading = setter('manualLoading')
  const setManualError = setter('manualError')
  const setManualDropped = setter('manualDropped')
  const setImportError = setter('importError')
  const setBusy = setter('busy')
  const setRefreshing = setter('refreshing')
  const setRefreshError = setter('refreshError')
  const setFrozen = setter('frozen')
  let lastRaw: State | undefined
  let snapshot: ReturnType<typeof project>
  function getSnapshot() {
    const raw = store.getSnapshot()
    if (raw !== lastRaw) {
      snapshot = project(raw)
      lastRaw = raw
    }
    return snapshot
  }
  function project(raw: State) {
    const { compLibraries, targetId, target, symbolChoice, symbolCatalog, newSymbolName, choice, manualResults, device, busy, refreshing, completed } = raw
    const targetOptions = (Array.isArray(compLibraries) ? compLibraries : []).map(lib => ({ lib, check: validateTargetLibrary(lib) }))
    const selectableTargets = targetOptions.filter(o => o.check.ok)
    const selectedTarget = targetOptions.find(o => o.lib.id === targetId) || null
    const draftSymbolChoice: SymbolLibraryChoice | null = symbolChoice?.mode === 'new' ? { mode: 'new', name: newSymbolName } : symbolChoice
    const symbolCheck = validateSymbolLibraryChoice(draftSymbolChoice, symbolCatalog)
    const manualChoice = choice?.mode === 'reuse' && manualResults ? manualResults.find(r => candidateIdentity(r) === choice.id) : null
    const deviceLabel = device ? device.symbolNames[0] || device.footprintName || device.id : ''
    const liveTarget = target ? (Array.isArray(compLibraries) ? compLibraries : []).find(l => l.id === target.id) || null : null
    const liveTargetCheck = target ? validateTargetLibrary(liveTarget) : { ok: false, reason: 'missing' }
    return { ...raw, targetOptions, selectableTargets, selectedTarget, selectedTargetUsable: !!selectedTarget?.check.ok,
      draftSymbolChoice, symbolCheck, manualChoice, deviceLabel, liveTargetCheck,
      canImport: !busy && !refreshing && !completed &&
        (raw.resultUnknown || (!!device && !!target && !!symbolChoice && !!choice && liveTargetCheck.ok)),
      frozenEdits: busy || refreshing || completed || raw.resultUnknown,
      canBeginNewIntent: completed && raw.refreshSucceeded && !busy && !refreshing }
  }
  const isCurrent = (epoch: number) => !disposed && active && epoch === viewEpoch
  const isFrozen = () => disposed || !active || getSnapshot().frozen
  function invalidateReads() { lookupGuard.invalidate(); manualGuard.invalidate(); symbolGuard.invalidate(); pendingLookup = null }
  function requestClose() {
    if (disposed || getSnapshot().busy || getSnapshot().refreshing) return false
    invalidateReads()
    options.onClose?.()
    return true
  }
  async function loadCompLibraries() {
    const ownEpoch = viewEpoch
    try {
      const items = await (options.loadCompLibraries ? options.loadCompLibraries() : options.api.compLibraries())
      if (!isCurrent(ownEpoch)) return null
      if (Array.isArray(items) && items !== getSnapshot().compLibraries) patch({ compLibraries: items })
      return items
    } catch (error) {
      if (isCurrent(ownEpoch)) patch({ toast: errorMessage(error) })
      return null
    }
  }
  function releaseTask() {
    taskOff?.(); taskOff = null; taskHandle = null
  }
  function watchTask(handle: TaskHandle, ownsTask: () => boolean) {
    if (disposed || !ownsTask()) return
    releaseTask(); taskHandle = handle
    const update = () => {
      if (disposed || taskHandle !== handle || !ownsTask()) return
      const current = handle.getSnapshot()
      if (!current?.state) return
      patch({ task: current })
      if (['succeeded', 'failed', 'cancelled'].includes(current.state)) releaseTask()
    }
    const off = handle.subscribe(update)
    if (disposed || taskHandle !== handle || !ownsTask()) off()
    else { taskOff = off; update() }
    options.onTask?.(handle)
  }
  async function cancelTask() {
    if (disposed || !taskHandle || !getSnapshot().task?.cancelable) return
    try { await taskHandle.cancel() } catch (error) { if (!disposed) patch({ toast: errorMessage(error) }) }
  }
  function clearChoice() { setChoice(null); setChoiceFrom('') }

  function clearFootprintIntent() {
    manualGuard.invalidate()
    clearChoice()
    setManualQuery(''); setManualResults(null); setManualLoading(false)
    setManualError(''); setManualDropped(0)
    setImportError('')
    intentOperationId = null
  }

  function clearSymbolSelection() {
    symbolGuard.invalidate()
    setSymbolCatalog(null); setSymbolLoading(false); setSymbolError('')
    setSymbolChoice(null); setNewSymbolName('')
    clearFootprintIntent()
  }

  function clearDerived() {
    releaseTask()
    patch({ task: null })
    clearSymbolSelection()
    manualGuard.invalidate()
    setManualQuery(''); setManualResults(null); setManualLoading(false)
    setManualError(''); setManualDropped(0)
    setDevice(null); setLookupError('')
    setTargetId(''); setTarget(null)
    clearChoice()
    setImportError('')
    intentOperationId = null
  }

  function changePartNumber(value: string) {
    if (isFrozen()) return
    setPartNumber(value)
    setInputError('')
    lookupGuard.invalidate()   // 编号一变，在途查找与 finally 全部作废
    pendingLookup = null   // 改了编号就允许（也必须）重新查找
    setLooking(false)
    clearDerived()
    setStep('lookup')
  }

  async function runLookup() {
    const { partNumber } = getSnapshot()
    const { api } = options
    const { plugin, action } = options.pluginAction
    if (isFrozen()) return
    const normalized = normalizeLcscId(partNumber)
    if (!normalized.ok) {
      setInputError(t(normalized.reason === 'empty' ? 'lcsc.errorEmptyId' : 'lcsc.errorBadId'))
      return
    }
    // 按钮的 disabled 要等重渲染才生效：同一个编号的重复 Enter/双击在这里同步挡掉
    const pending = pendingLookup
    if (pending && lookupGuard.isCurrent(pending.token) && pending.value === normalized.value) return
    const token = lookupGuard.begin()
    const ownEpoch = viewEpoch
    const ownsTask = () => isCurrent(ownEpoch) && lookupGuard.isCurrent(token)
    pendingLookup = { token, value: normalized.value }
    clearDerived()
    setInputError('')
    setLooking(true)
    try {
      const wrapper = await api.executePlugin(plugin.id, {
        action: action?.analyze_action || 'analyze',
        lcsc_id: normalized.value,
      }, handle => { if (ownsTask()) watchTask(handle, ownsTask) })
      if (!lookupGuard.isCurrent(token)) return
      const parsed = parseAnalyzeResult(wrapper)
      if (!parsed.ok) { setLookupError(parsed.error); return }
      setDevice(parsed.data)
      setStep('target')
      loadCompLibraries?.()   // 进入目标库步取最新列表（失败不影响已完成的查找）
    } catch (cause) {
      if (!lookupGuard.isCurrent(token)) return
      setLookupError(errorMessage(cause))
    } finally {
      if (lookupGuard.isCurrent(token)) setLooking(false)
      // 只由当前请求身份清防重标记：同编号 ≠ 同请求。旧 A1 晚返回时 A2 仍在飞，
      // 按编号比较会把 A2 的防重保护清掉，下一次 Enter 就会重复发请求。
      if (pendingLookup?.token === token) pendingLookup = null
    }
  }

  function selectTarget(lib: Library) {
    const { targetId } = getSnapshot()
    if (isFrozen()) return
    if (targetId === lib.id) return
    clearSymbolSelection()
    setTargetId(lib.id)
    clearChoice()               // 换目标 → 旧的封装确认不再适用
    setImportError('')
    intentOperationId = null
  }

  function confirmTarget() {
    const { selectableTargets, targetId } = getSnapshot()
    if (isFrozen()) return
    const picked = selectableTargets.find(o => o.lib.id === targetId)
    if (!picked) return
    setTarget(targetSnapshot(picked.lib))
    setImportError('')
    intentOperationId = null
    setStep('symbol')
    loadSymbolLibraries(picked.lib.id)
  }

  function backToTargets() {
    if (isFrozen()) return
    clearSymbolSelection()
    setStep('target')
  }

  async function loadSymbolLibraries(id?: string) {
    const { api } = options
    const { target } = getSnapshot()
    if (id === undefined) id = target?.id
    if (isFrozen() || !id) return
    const token = symbolGuard.begin()
    setSymbolLoading(true); setSymbolError('')
    // 读取期间保留用户选择，阻断下一步；读取失败不能沿用旧列表。
    setSymbolCatalog(null)
    try {
      const parsed = parseSymbolLibraries(await api.componentSymbolLibraries(id))
      if (!symbolGuard.isCurrent(token)) return
      if (!parsed.ok) { setSymbolError(t('lcsc.symbolReason.badResponse')); return }
      setSymbolCatalog(parsed)
    } catch (cause) {
      if (symbolGuard.isCurrent(token)) setSymbolError(errorMessage(cause))
    } finally {
      if (symbolGuard.isCurrent(token)) setSymbolLoading(false)
    }
  }

  function selectSymbolLibrary(next: SymbolLibraryChoice) {
    if (isFrozen()) return
    setSymbolChoice(next)
    clearFootprintIntent()
  }

  function confirmSymbolLibrary() {
    const { symbolLoading, symbolCheck } = getSnapshot()
    if (isFrozen() || symbolLoading || !symbolCheck.ok) return
    symbolGuard.invalidate()
    setSymbolChoice(symbolCheck.choice)
    if (symbolCheck.choice.mode === 'new') setNewSymbolName(symbolCheck.choice.name)
    clearFootprintIntent()
    setStep('footprint')
  }

  function backToSymbols() {
    if (isFrozen()) return
    clearFootprintIntent()
    setStep('symbol')
    loadSymbolLibraries()
  }

  function pickCandidate(candidate: Candidate, source: string) {
    if (isFrozen()) return
    if (!candidateSelectable(candidate)) return
    const next = candidateChoice(candidate)
    if (!next) return
    setChoice(next)
    setChoiceFrom(source)
    setImportError('')
    intentOperationId = null
  }

  function pickNew() {
    if (isFrozen()) return
    setChoice({ mode: 'new' })
    setChoiceFrom('new')
    setImportError('')
    intentOperationId = null
  }

  async function runManualSearch(value: string) {
    const { api } = options
    if (isFrozen()) return
    setManualQuery(value)
    const token = manualGuard.begin()
    setManualLoading(true)
    setManualError('')
    try {
      const results = await api.searchFootprints(value, '')
      if (!manualGuard.isCurrent(token)) return
      const sanitized = sanitizeCandidates(results)
      // 损坏的响应（null / 非数组）要说出来，不能显示成“没有结果”
      if (!sanitized.ok) setManualError(t('lcsc.manualBadResponse'))
      setManualResults(sanitized.items)
      setManualDropped(sanitized.dropped)
    } catch (cause) {
      if (!manualGuard.isCurrent(token)) return
      setManualResults([])
      setManualDropped(0)
      setManualError(errorMessage(cause))
    } finally {
      if (manualGuard.isCurrent(token)) setManualLoading(false)
    }
  }

  function reasonText(reason: string) {
    return t(`lcsc.reason.${reason}`)
  }

  async function refreshAfterImport() {
    const { onRefresh, refreshSymbols, loadLibraries, loadStatus } = options
    const ownEpoch = viewEpoch
    if (!isCurrent(ownEpoch)) return false
    if (getSnapshot().refreshing) return false   // 同步防重：双击重试只刷新一次

    setFrozen(true)

    setRefreshing(true)
    setRefreshError('')
    patch({ refreshSucceeded: false })
    try {
      // Public commands resolve void only after the host has published all
      // required reads; legacy modal callers still provide three raw loaders.
      if (onRefresh) {
        await onRefresh()
        if (!isCurrent(ownEpoch)) return false
        patch({ refreshSucceeded: true })
        return true
      }
      const steps = [
        ['symbols', refreshSymbols],
        ['libraries', loadLibraries],
        ['status', loadStatus],
      ] as const
      for (const [kind, load] of steps) {
        const result = await load?.()
        if (!isCurrent(ownEpoch)) return false
        const check = refreshOutcome(kind, result)
        if (!check.ok) {
          setRefreshError(t(`lcsc.refreshReason.${check.reason}`))
          return false
        }
      }
      patch({ refreshSucceeded: true })
      return true
    } catch (cause) {
      if (!isCurrent(ownEpoch)) return false
      setRefreshError(errorMessage(cause))
      return false
    } finally {
      if (isCurrent(ownEpoch)) setRefreshing(false)
    }
  }

  function applyPreflightFailure(result: ProviderResult | undefined, target: Target) {
    const code = result?.code ?? ''
    if (['target_changed', 'target_missing', 'target_disabled', 'target_locked', 'target_protected',
      'target_paths', 'target_protected_path'].includes(code)) {
      const current = result?.current_target
      const remaining = getSnapshot().compLibraries.filter(item => item.id !== target.id)
      const live = current && current.id === target.id ? current : null
      clearSymbolSelection()
      patch({ compLibraries: live ? [live, ...remaining] : remaining,
        target: live ? targetSnapshot(live) : null, targetId: live?.id || '', step: 'target' })
      if (code === 'target_changed') return t('lcsc.errorTargetChanged')
      if (code === 'target_missing') return t('lcsc.errorTargetGone')
      return reasonText(validateTargetLibrary(live).reason) || result?.error
    }
    if (['symbol_conflict', 'symbol_changed', 'symbol_missing'].includes(code)) {
      clearSymbolSelection()
      setStep('symbol')
    } else if (code === 'footprint_unavailable') {
      const oldChoice = getSnapshot().choice
      const device = getSnapshot().device
      clearFootprintIntent()
      if (device && oldChoice?.id) setDevice({
        ...device, candidates: device.candidates.filter(candidate => candidateIdentity(candidate) !== oldChoice.id),
      })
    }
    return result?.error || ''
  }

  async function submitImport(retry: boolean) {
    const { completed, device, target, symbolChoice, choice, partNumber, resultUnknown } = getSnapshot()
    const { api } = options
    const toastMsg = options.toastMsg || (toast => patch({ toast }))
    const { plugin } = options.pluginAction
    const ownEpoch = viewEpoch
    if (!isCurrent(ownEpoch)) return false
    if ((!resultUnknown && getSnapshot().frozen) || getSnapshot().busy || getSnapshot().refreshing || completed) return
    if (!device || !target || !symbolChoice || !choice || (retry && !getSnapshot().canRetryIntent)) return
    // 同步冻结：从这一刻起到关闭为止，编辑/查找/返回/关闭全部拒绝（React 重渲染
    // 之前用户就能再点一次，只靠 disabled 挡不住）。
    setFrozen(true)

    setBusy(true)
    setImportError('')
    let submitted = false
    let reloadSymbols = false
    let sending = false
    try {
      const operationId = intentOperationId || newOperationId()
      intentOperationId = operationId
      let outcome
      if (resultUnknown) {
        const record = await api.importOperation(operationId)
        if (!isCurrent(ownEpoch)) return
        if (record?.ok === true) outcome = { ok: true, data: record }
        else if (record === null && !retry) {
          patch({ canRetryIntent: true, importError: t('lcsc.importResultUnknown') })
          return
        } else if (record !== null) {
          setImportError(t('lcsc.importResultUnknown'))
          return
        }
      }
      if (!outcome) {
        const normalized = normalizeLcscId(partNumber)
        const body = buildImportBody({
          lcscId: device.id || (normalized.ok ? normalized.value : ''),
          targetComponentLibraryId: target.id,
          symbolLibraryChoice: symbolChoice,
          choice, operationId, target,
        })
        const ownsTask = () => isCurrent(ownEpoch) && intentOperationId === operationId
        sending = true
        const wrapper = await api.executePlugin(plugin.id, body,
          handle => { if (ownsTask()) watchTask(handle, ownsTask) })
        if (!isCurrent(ownEpoch)) return
        outcome = pluginOutcome(wrapper)
        if (!outcome.ok) {
          if (resultUnknown || wrapper?.uncertain === true ||
            wrapper?.plugin_result?.code === 'operation_in_progress') {
            patch({ resultUnknown: true, canRetryIntent: false,
              importError: `${t('lcsc.importResultUnknown')} ${outcome.error}` })
          } else {
            const error = applyPreflightFailure(wrapper?.plugin_result, target)
            reloadSymbols = getSnapshot().step === 'symbol'
            setImportError(error || outcome.error)
          }
          return
        }
      }
      submitted = true
      // 写入已经发生：先把意图标记为完成，再刷新。刷新失败也不能重发 import ——
      // completed 与 operation_id 都保留，重试只重试刷新。
      patch({ completed: true, resultUnknown: false, canRetryIntent: false })
      const out: ProviderResult = outcome.data || {}
      toastMsg?.(t(out.mode === 'reuse' ? 'plugin.footprintReused' : 'plugin.footprintNew',
        { name: out.footprint_reference || out.footprintReference || out.reused_from || '' }))
    } catch (cause) {
      if (!isCurrent(ownEpoch)) return false
      if (sending && uncertainFailure(cause))
        patch({ resultUnknown: true, canRetryIntent: false })
      setImportError(errorMessage(cause))
    } finally {
      if (isCurrent(ownEpoch)) {
        // A committed intent stays frozen even when its refresh fails.
        if (!submitted && !getSnapshot().resultUnknown) setFrozen(false)
        setBusy(false)
        if (reloadSymbols) void loadSymbolLibraries()
      }
    }
    // 刷新完成之后才关闭；刷新失败时弹窗留着，并给出重试刷新的入口
    if (submitted && await refreshAfterImport()) options.onClose?.()
  }

  const runImport = () => submitImport(false)
  const retrySameIntent = () => submitImport(true)

  function beginNewIntent() {
    if (disposed || !active || !getSnapshot().canBeginNewIntent) return false
    viewEpoch++
    invalidateReads()
    releaseTask()
    intentOperationId = null
    patch({ ...initial, task: null, toast: '' })
    return true
  }

  // “完成”收尾：与 beginNewIntent 相同的视图清理，但不要求 refreshSucceeded ——
  // 导入意图已提交成功（completed）即可收尾；刷新失败想直接放弃也允许。
  // busy/refreshing 期间仍然拒绝，避免打断进行中的刷新。
  function finishIntent() {
    const { busy, refreshing, completed } = getSnapshot()
    if (disposed || !active || !completed || busy || refreshing) return false
    viewEpoch++
    invalidateReads()
    releaseTask()
    intentOperationId = null
    patch({ ...initial, task: null, toast: '' })
    return true
  }

  function configure(next: Partial<ModelOptions>) {
    if (disposed) return
    options = { ...options, ...next }
    if (next.pluginAction !== undefined && next.pluginAction !== getSnapshot().pluginAction) patch({ pluginAction: next.pluginAction })
    if (next.compLibraries !== undefined && next.compLibraries !== configuredCompLibraries) {
      configuredCompLibraries = next.compLibraries
      patch({ compLibraries: next.compLibraries })
    }
  }
  function activate() { if (!disposed) active = true }
  function suspend() {
    if (disposed) return
    active = false; viewEpoch++; invalidateReads()
    patch({ looking: false, symbolLoading: false, manualLoading: false })
  }
  function start() {
    if (disposed) return Promise.resolve(null)
    activate()
    if (!started) { started = true; return loadCompLibraries() }
    return Promise.resolve(getSnapshot().compLibraries)
  }
  function dispose() {
    if (disposed) return
    active = false; viewEpoch++; invalidateReads(); releaseTask()
    options.api?.dispose?.(); disposed = true; store.dispose()
  }
  return { getSnapshot, subscribe: store.subscribe, configure, activate, suspend, start, dispose, requestClose, beginNewIntent, finishIntent,
    loadCompLibraries, cancelTask, clearChoice, clearFootprintIntent, clearSymbolSelection, clearDerived, changePartNumber, runLookup, selectTarget, confirmTarget, backToTargets, loadSymbolLibraries, selectSymbolLibrary, confirmSymbolLibrary, backToSymbols, pickCandidate, pickNew, runManualSearch, reasonText, refreshAfterImport, runImport, retrySameIntent, setNewSymbolName, isFrozen }
}
