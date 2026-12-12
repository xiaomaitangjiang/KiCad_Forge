import type { Issue, WorkspaceSettings } from '../models/workspace.ts'
import { useState, useEffect, useMemo, useCallback, useSyncExternalStore } from 'react'
import { api } from '../api.ts'
import { createStatusModel } from '../lib/desktopSession.ts'
import { createRequestModel } from '../models/request.ts'

/// 请求状态：data / error / loading 三者都暴露 ——
/// 只吞掉异常会让「加载失败」和「空」看起来一样。
/// load() 仍返回本次结果（失败为 null），方便调用方直接使用新值。
export function useRequest<T, A extends unknown[] = []>(fn: (...args: A) => Promise<T>, deps: React.DependencyList = [], validate?: (result: T) => boolean, eager = true) {
  const [model] = useState(() => createRequestModel<T, A>())
  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)
  // Preserve the existing caller-specified dependency contract. An inline fn
  // with [] keeps its first closure, just as the previous useCallback did.
  const source = useMemo(() => ({ read: fn, validate }), deps) // eslint-disable-line react-hooks/exhaustive-deps
  const loadTracked = useCallback((...args: A) => model.loadTracked(source.read, args, source.validate), [model, source])
  const load = useCallback((...args: A) => model.load(source.read, args, source.validate), [model, source])

  useEffect(() => {
    model.activate()
    // eager=false：只登记状态，由调用方在用户动作时 load()。
    // 自动匹配是全量启发式计算，不适合在首屏无条件发起。
    if (eager) model.load(source.read, undefined, source.validate)
    return model.invalidate
  }, [eager, model, source])

  return { data: snapshot.data, error: snapshot.error, loading: snapshot.status === 'loading',
    load, loadTracked, setData: model.setData, setError: model.setError }
}

/// 全库统计：专用状态模型，和普通请求不同。
/// 忙态/缺字段/读取失败都保留最后一份有效统计并标记过期；
/// 首次未知保持 known=false（显示占位符），绝不把未知伪装成 0。
/// 后台心跳的有效响应也经同一模型发布（beginHeartbeatStatus/publishHeartbeatStatus），
/// 因此统计不会在心跳恢复后还停留在忙态时被清空。
export function useStatus() {
  const [model] = useState(createStatusModel)
  const snapshot = useSyncExternalStore(model.subscribe, model.getSnapshot, model.getSnapshot)

  const loadStatusTracked = useCallback(async (signal?: AbortSignal) => {
    const token = model.beginRead()
    try {
      const payload = await api.status(signal)
      if (signal?.aborted) return model.abortRead(token)
      return model.publish(token, payload)
    } catch (error) {
      if (signal?.aborted) return model.abortRead(token)
      return model.fail(token, error)
    }
  }, [model])

  // 旧接口：返回本次发布的新统计；忙态/失败返回 null（调用方保留旧值）。
  const loadStatus = useCallback(async () => {
    const outcome = await loadStatusTracked()
    return outcome.status === 'published' && 'data' in outcome ? outcome.data : null
  }, [loadStatusTracked])

  useEffect(() => {
    model.activate()
    loadStatusTracked()
    return model.deactivate
  }, [loadStatusTracked, model])

  const beginHeartbeatStatus = useCallback(() => model.beginHeartbeat(), [model])
  const publishHeartbeatStatus = useCallback((event: Parameters<typeof model.observeHeartbeat>[0]) => model.observeHeartbeat(event), [model])

  return { status: snapshot, loadStatus, loadStatusTracked, beginHeartbeatStatus, publishHeartbeatStatus }
}

export function useLibraries() {
  const { data: libraries, error, load: loadLibraries, loadTracked: loadLibrariesTracked, setData: setLibraries } = useRequest(api.libraries, [], Array.isArray)
  return { libraries: Array.isArray(libraries) ? libraries : [], librariesError: error,
           loadLibraries, loadLibrariesTracked, setLibraries }
}

export function usePlugins() {
  const { data: plugins, load: loadPlugins, setData: setPlugins } = useRequest(api.plugins)
  return { plugins: Array.isArray(plugins) ? plugins : [], loadPlugins, setPlugins }
}

export function useIssues(componentLibraryId = '') {
  const { data: result, load, loadTracked, setData } = useRequest(
    async (scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean }) => {
      const target = scope ?? (componentLibraryId ? { component_library_id: componentLibraryId } : {})
      const list = await api.check(target)
      if (!Array.isArray(list)) return null
      return { scope: componentLibraryId, items: list }
    },
    [componentLibraryId],
    value => value !== null && Array.isArray(value.items),
  )
  const issues = result && result.scope === componentLibraryId ? result.items : []
  const loadIssues = useCallback(async (scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean }) => {
    const res = await load(scope)
    return res ? res.items : null
  }, [load])
  const loadIssuesTracked = useCallback(async (scope?: { component_library_id?: string; library_id?: string; include_orphans?: boolean }) => {
    const outcome = await loadTracked(scope)
    if (outcome.status === 'published' && 'data' in outcome && outcome.data) {
      return { ...outcome, data: outcome.data.items }
    }
    return outcome
  }, [loadTracked])
  const setIssues = useCallback((next: Issue[] | null | ((old: Issue[] | null) => Issue[] | null)) => {
    setData(prev => {
      const current = prev && prev.scope === componentLibraryId ? prev.items : []
      const resolved = typeof next === 'function' ? next(current) : next
      return resolved === null ? null : { scope: componentLibraryId, items: resolved }
    })
  }, [componentLibraryId, setData])
  return { issues, loadIssues, loadIssuesTracked, setIssues }
}

export function useSettings() {
  const { data, load: loadSettings } = useRequest(api.loadConfig)
  // Expose the server snapshot on the same render that flips configReady.
  // A separate useEffect(state) left workbench hydration reading the previous
  // empty object for one frame; under load that frame can win the layout race.
  const [local, setLocal] = useState<WorkspaceSettings | null>(null)
  const settings = local ?? data ?? {}
  const setSettings = useCallback((next: React.SetStateAction<WorkspaceSettings>) => {
    setLocal(previous => (typeof next === 'function'
      ? next(previous ?? data ?? {})
      : next))
  }, [data])
  useEffect(() => { setLocal(null) }, [data])
  // data 为 null 才代表配置还没回来；{} 是合法空配置，不能拿它判断就绪。
  const configReady = data !== null && data !== undefined
  return { settings, setSettings, loadSettings, configReady }
}

export function useComponentLibraries() {
  const { data: libs, error, load: loadCompLibraries, setData: setCompLibraries } = useRequest(api.compLibraries)
  return { compLibraries: Array.isArray(libs) ? libs : [], compLibrariesReady: libs !== null || Boolean(error),
    loadCompLibraries, setCompLibraries }
}
